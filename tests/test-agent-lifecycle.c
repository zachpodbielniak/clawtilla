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

#define _GNU_SOURCE   /* renameat2() */

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "clawt-store-writer.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include "usage/clawt-usage-private.h"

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
    /*
     * Where workspaces go, from the fixture's directory; NULL is a root
     * of their own.  "state/agents" is what a fleet that says nothing
     * about it has: each workspace is its agent's state directory.
     */
    const gchar  *workspaces;
    const gchar  *before;    /* a link to the state directory, made first */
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
    clawt_store_writer_flush_removals();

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
        "  workspace_root: \"%s/%s\"\n"
        "  exchange_dir: \"%s/exchange\"\n"
        "  libreclaw_binary: \"%s\"\n"
        "%s",
        modules, fixture->dir, fixture->dir, fixture->dir, fixture->dir,
        fixture->dir, fixture->dir,
        fixture->workspaces != NULL ? fixture->workspaces : "agents",
        fixture->dir, binary, agents);
    g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1, NULL));

    if (fixture->before != NULL) {
        g_autofree gchar *state = g_build_filename(fixture->dir, "state",
                                                   NULL);
        g_autofree gchar *link = g_build_filename(fixture->dir,
                                                  fixture->before, NULL);

        g_assert_cmpint(g_mkdir(state, 0700), ==, 0);
        g_assert_cmpint(symlink(state, link), ==, 0);
    }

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
    g_autofree gchar *dir = g_build_filename(
        fixture->dir,
        fixture->workspaces != NULL ? fixture->workspaces : "agents", id,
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
    clawt_store_writer_flush_removals();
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
    clawt_store_writer_flush_removals();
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

/* The thread that removes trees, held up as by one that takes long. */
typedef struct {
    GMutex   lock;
    GCond    cond;
    gboolean open;
} Gate;

static void
gate_wait(gpointer data)
{
    Gate *gate = data;

    g_mutex_lock(&gate->lock);
    while (!gate->open)
        g_cond_wait(&gate->cond, &gate->lock);
    g_mutex_unlock(&gate->lock);
}

static void
gate_open(Gate *gate)
{
    g_mutex_lock(&gate->lock);
    gate->open = TRUE;
    g_cond_broadcast(&gate->cond);
    g_mutex_unlock(&gate->lock);
}

/*
 * What a removed agent left can take long to remove, and that is nobody
 * else's wait: the stores go on being written meanwhile.  Until it is
 * over the removal is on the record and is not reported as done, and a
 * daemon that stops first leaves the rest to its next start (VENTURE
 * #1030).
 */
static void
test_a_long_removal_is_waited_for_by_nobody(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *file = NULL;
    g_autofree gchar *record = NULL;
    g_autofree gchar *text = NULL;
    Gate gate;
    Ask removal;

    g_mutex_init(&gate.lock);
    g_cond_init(&gate.cond);
    gate.open = FALSE;

    fixture_setup(&fixture, ONE_AGENT);
    file = put_file(&fixture, "kudu");
    record = g_build_filename(fixture.dir, "state", "teardowns", "kudu.yaml",
                              NULL);

    clawt_store_writer_push_removal(gate_wait, &gate, NULL);
    ask_begin(&fixture, &removal, "agent.remove",
              "{\"agent\":\"kudu\",\"remove_files\":true}");
    while (agent_of(&fixture, "kudu") != NULL)
        g_main_context_iteration(fixture.context, TRUE);

    /* The writer comes to the end of its queue with the removal under way. */
    clawt_store_writer_flush();
    g_assert_true(g_file_test(file, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_get_contents(record, &text, NULL, NULL));
    ask_refused(&fixture, "agent.create",
                "{\"id\":\"kudu\",\"start\":false}", "still being removed");

    gate_open(&gate);
    ask_wait(&fixture, &removal);
    g_assert_no_error(removal.error);
    ask_clear(&removal);
    g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(record, G_FILE_TEST_EXISTS));

    /* And with nobody to answer later, by a daemon that does not wait. */
    gate.open = FALSE;
    g_free(file);
    file = put_file(&fixture, "oryx");
    g_free(record);
    record = g_build_filename(fixture.dir, "state", "teardowns", "oryx.yaml",
                              NULL);
    clawt_store_writer_flush_removals();
    clawt_store_writer_push_removal(gate_wait, &gate, NULL);
    clawt_store_writer_set_flush_limit(1);
    {
        g_autoptr(JsonNode) reply = handle(
            &fixture, "agent.remove",
            "{\"agent\":\"oryx\",\"remove_files\":true}");
        g_autofree gchar *said = json_to_string(reply, FALSE);

        g_assert_nonnull(strstr(said, "still being removed"));
    }
    clawt_store_writer_set_flush_limit(0);
    g_assert_true(g_file_test(file, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(record, G_FILE_TEST_EXISTS));

    gate_open(&gate);
    fixture_down(&fixture);
    g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(record, G_FILE_TEST_EXISTS));
    {
        /* Where a daemon that ended in the middle of one kept its config. */
        g_autofree gchar *launch = g_build_filename(fixture.dir, "state",
                                                    "launch", NULL);
        g_autofree gchar *left = g_build_filename(launch, ".forget-abcdef",
                                                  NULL);
        g_autofree gchar *config = g_build_filename(left, "config.yaml",
                                                    NULL);
        g_autofree gchar *other = g_build_filename(launch, "somebody",
                                                   "config.yaml", NULL);

        write_file(config, "ai: {}\n");
        write_file(other, "ai: {}\n");
        fixture.resuming = "oryx";
        fixture_up(&fixture);
        wait_removed(&fixture);
        clawt_store_writer_flush_removals();
        g_assert_false(g_file_test(left, G_FILE_TEST_EXISTS));
        g_assert_true(g_file_test(other, G_FILE_TEST_EXISTS));
    }
    g_assert_false(g_file_test(record, G_FILE_TEST_EXISTS));

    fixture_teardown(&fixture);
    g_mutex_clear(&gate.lock);
    g_cond_clear(&gate.cond);
}

/* The longest the loop was away between two looks at the clock. */
typedef struct {
    gint64 last;
    gint64 longest;
} Gap;

static gboolean
on_gap(gpointer data)
{
    Gap *gap = data;
    gint64 now = g_get_monotonic_time();

    gap->longest = MAX(gap->longest, now - gap->last);
    gap->last = now;
    return G_SOURCE_CONTINUE;
}

/*
 * What a workspace's commands are is read on a worker: the agent decides
 * how much there is to read, and the daemon has others to answer (VENTURE
 * #1030).
 */
static void
test_reading_commands_keeps_the_loop(void)
{
    static const gchar *const kinds[] = { "skill.commands", "skill.expand" };
    Fixture fixture = { 0 };
    g_autofree gchar *top = NULL;
    g_autofree gchar *ship = NULL;
    gint64 took = G_MAXINT64;
    guint i;

    fixture_setup(&fixture,
                  "agents:\n  - id: kudu\n    model:\n"
                  "      provider: claude-code\n    computer:\n"
                  "      type: container\n      confine_tools: true\n"
                  "    runtime:\n      autostart: false\n");
    top = clawt_agent_config_get_workspace(config_of(&fixture, "kudu"));
    ship = g_build_filename(top, ".claude", "commands", "ship.md", NULL);
    write_file(ship, "Ship it.\n");
    for (i = 0; i < 15000; i++) {
        g_autofree gchar *name = g_strdup_printf("%u", i);
        g_autofree gchar *dir = g_build_filename(top, ".claude", "commands",
                                                 name, NULL);

        g_assert_cmpint(g_mkdir(dir, 0700), ==, 0);
    }

    for (i = 0; i < 3; i++) {
        gint64 start = g_get_monotonic_time();
        g_autoptr(GPtrArray) commands =
            clawt_skill_commands_list(config_of(&fixture, "kudu"));

        g_assert_nonnull(commands);
        took = MIN(took, g_get_monotonic_time() - start);
    }

    for (i = 0; i < G_N_ELEMENTS(kinds); i++) {
        g_autoptr(GSource) source = g_timeout_source_new(1);
        Gap gap = { 0, 0 };
        Ask ask;

        g_source_set_callback(source, on_gap, &gap, NULL);
        g_source_attach(source, fixture.context);
        gap.last = g_get_monotonic_time();
        ask_begin(&fixture, &ask, kinds[i],
                  "{\"agent\":\"kudu\",\"name\":\"ship\"}");
        ask_wait(&fixture, &ask);
        g_source_destroy(source);
        g_assert_no_error(ask.error);
        {
            g_autofree gchar *said = json_to_string(ask.reply, FALSE);

            g_assert_nonnull(strstr(said, i == 0 ? "\"ship\"" : "Ship it."));
        }
        ask_clear(&ask);
        g_test_message("%s: %" G_GINT64_FORMAT " us of work, away for %"
                       G_GINT64_FORMAT, kinds[i], took, gap.longest);
        g_assert_cmpint(gap.longest, <, took / 2);
    }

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

/* Files that could not be removed stay on the record until they are. */
static void
test_what_is_left_stays_on_the_record(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *file = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *inner = NULL;
    g_autofree gchar *kept = NULL;
    g_autofree gchar *record = NULL;

    fixture_setup(&fixture, QEMU_AGENT);
    fixture_down(&fixture);

    file = put_file(&fixture, "gnu");
    dir = g_path_get_dirname(file);
    inner = g_build_filename(dir, "locked", NULL);
    kept = g_build_filename(inner, "file", NULL);
    write_file(kept, "x\n");
    g_assert_cmpint(g_chmod(inner, 0500), ==, 0);
    record = put_record(&fixture, "gnu", dir, FALSE);

    fixture_up(&fixture);
    wait_removed(&fixture);
    g_assert_true(g_file_test(kept, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(record, G_FILE_TEST_EXISTS));
    fixture_down(&fixture);

    g_assert_cmpint(g_chmod(inner, 0700), ==, 0);
    fixture_up(&fixture);
    wait_removed(&fixture);
    g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(record, G_FILE_TEST_EXISTS));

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
    clawt_store_writer_flush_removals();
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
    g_autofree gchar *store = NULL;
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
    store = g_build_filename(fixture.dir, "state", "stores", "stray", NULL);
    g_assert_cmpint(g_mkdir_with_parents(store, 0700), ==, 0);
    ask_ok(&fixture, "agent.forget", "{\"id\":\"stray\"}");
    g_assert_false(g_file_test(store, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(stray, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(first, G_FILE_TEST_IS_DIR));

    g_free(put_file(&fixture, "stray"));
    ask_ok(&fixture, "agent.forget", "{\"id\":\"stray\"}");
    g_assert_false(g_file_test(stray, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(second, G_FILE_TEST_IS_DIR));

    /*
     * One name for all of it: the store of `.3.discarded` is found by that
     * name, and `.2.discarded` was free for this one, there being no store
     * the last time.
     */
    g_free(put_file(&fixture, "stray"));
    g_assert_cmpint(g_mkdir_with_parents(store, 0700), ==, 0);
    ask_ok(&fixture, "agent.forget", "{\"id\":\"stray\"}");
    {
        g_autofree gchar *third = g_strconcat(stray, ".3.discarded", NULL);
        g_autofree gchar *kept = g_strconcat(store, ".3.discarded", NULL);

        g_assert_true(g_file_test(third, G_FILE_TEST_IS_DIR));
        g_assert_true(g_file_test(kept, G_FILE_TEST_IS_DIR));
    }

    fixture_teardown(&fixture);
}

#define RENAME "{\"from\":\"kudu\",\"to\":\"zebra\"}"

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
        " sed 's/[.]/\\\\&/g')\\$\" ] || [ \"$4\" = \"name=^$n\\$\" ]"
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

    clawt_store_writer_flush_removals();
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
    clawt_store_writer_flush_removals();
    g_assert_false(g_file_test(transcript, G_FILE_TEST_EXISTS));

    clawt_daemon_rename_set_podman(NULL);
    fixture_teardown(&fixture);
}

/*
 * What an agent with computer.confine_tools is started from is under
 * <state_dir>/launch/<id>/, and nowhere else (VENTURE #1030).
 */
static void
assert_launched_from(Fixture *fixture, const gchar *id)
{
    static const gchar *const files[] = {
        "config.yaml", "claude-settings.json", "mcp.json"
    };
    g_autofree gchar *launch = g_build_filename(fixture->dir, "state",
                                                "launch", id, NULL);
    g_autofree gchar *config = g_build_filename(launch, "config.yaml", NULL);
    g_autofree gchar *settings = g_build_filename(launch,
                                                  "claude-settings.json",
                                                  NULL);
    g_autofree gchar *servers = g_build_filename(launch, "mcp.json", NULL);
    g_autofree gchar *text = NULL;
    g_autoptr(LcConfig) parsed = lc_config_new();
    g_autoptr(GError) error = NULL;
    guint i;

    clawt_daemon_render_flush(fixture->daemon);

    for (i = 0; i < G_N_ELEMENTS(files); i++) {
        g_autofree gchar *here = g_build_filename(launch, files[i], NULL);
        g_autofree gchar *beside = g_build_filename(
            fixture->dir, "state", "agents", id, files[i], NULL);

        g_test_message("%s", here);
        g_assert_true(g_file_test(here, G_FILE_TEST_IS_REGULAR));
        g_assert_false(g_file_test(beside, G_FILE_TEST_EXISTS));
    }

    g_assert_true(lc_config_load_from_path(parsed, config, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(lc_config_get_ai_claude_settings(parsed), ==,
                    settings);
    g_assert_true(g_file_get_contents(config, &text, NULL, NULL));
    g_assert_nonnull(strstr(text, "mcp_config:"));
    g_assert_nonnull(strstr(text, servers));
}

static void
test_a_confined_agents_files_are_apart(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *box_name = NULL;
    g_autofree gchar *old_config = NULL;
    g_autofree gchar *old_settings = NULL;
    g_autofree gchar *old_launch = NULL;
    g_autofree gchar *new_launch = NULL;

    /* A default fleet: a workspace is its agent's state directory. */
    fixture.workspaces = "state/agents";
    fixture_setup(&fixture, BOXED_AGENT);
    box_name = fake_podman(&fixture, FALSE);
    old_config = g_build_filename(fixture.dir, "state", "agents", "kudu",
                                  "config.yaml", NULL);
    old_settings = g_build_filename(fixture.dir, "state", "agents", "kudu",
                                    "claude-settings.json", NULL);
    old_launch = g_build_filename(fixture.dir, "state", "launch", "kudu",
                                  NULL);
    g_assert_true(g_file_test(old_config, G_FILE_TEST_EXISTS));

    /* turned on later */
    ask_ok(&fixture, "agent.set",
           "{\"agent\":\"kudu\",\"key\":\"computer.confine_tools\","
           "\"value\":\"true\"}");
    assert_launched_from(&fixture, "kudu");

    /* the first start after an upgrade, from the old release's layout */
    fixture_down(&fixture);
    clawt_test_remove_tree(old_launch);
    write_file(old_config, "ai: {}\n");
    write_file(old_settings, "{}\n");
    fixture_up(&fixture);
    assert_launched_from(&fixture, "kudu");

    /* and under another name */
    ask_ok(&fixture, "agent.rename", "{\"from\":\"kudu\",\"to\":\"zebra\"}");
    assert_launched_from(&fixture, "zebra");
    new_launch = g_build_filename(old_launch, "claude-settings.json", NULL);
    g_assert_false(g_file_test(new_launch, G_FILE_TEST_EXISTS));

    clawt_daemon_rename_set_podman(NULL);
    fixture_teardown(&fixture);
}

/*
 * An agent that could write in a login directory is refused at each door
 * the reach or the switch comes through, and at the start.
 */
static void
test_a_login_in_reach_is_refused(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *box_name = NULL;
    g_autofree gchar *login = NULL;
    g_autofree gchar *folder = NULL;
    g_autofree gchar *mount = NULL;
    g_autofree gchar *shared = NULL;
    g_autofree gchar *readable = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *on = "{\"agent\":\"kudu\",\"key\":"
                      "\"computer.confine_tools\",\"value\":\"true\"}";

    fixture_setup(&fixture, BOXED_AGENT
                  "  - id: oryx\n    computer:\n      type: host\n"
                  "      confine_tools: true\n      host:\n"
                  "        confirm_host_control: true\n");
    box_name = fake_podman(&fixture, FALSE);
    folder = g_build_filename(fixture.dir, "keep", NULL);
    login = g_build_filename(folder, "login", NULL);
    g_assert_cmpint(g_mkdir_with_parents(login, 0700), ==, 0);
    g_assert_true(clawt_config_add_account(fixture.daemon->config, "spare",
                                           "claude-code", login, NULL,
                                           &error));
    g_assert_no_error(error);

    mount = g_strdup_printf("{\"agent\":\"kudu\",\"source\":\"%s\","
                            "\"target\":\"/x\",\"mode\":\"rw\"}", folder);
    readable = g_strdup_printf("{\"agent\":\"kudu\",\"source\":\"%s\","
                               "\"target\":\"/y\",\"mode\":\"ro\"}", folder);
    shared = g_strdup_printf("{\"source\":\"%s\",\"target\":\"/z\","
                             "\"mode\":\"rw\"}", folder);

    /* the folder first, then the switch */
    ask_ok(&fixture, "agent.mount.add", mount);
    ask_refused(&fixture, "agent.set", on, "account 'spare'");
    ask_ok(&fixture, "agent.mount.remove",
           "{\"agent\":\"kudu\",\"target\":\"/x\"}");

    /* the switch first, then the folder */
    ask_ok(&fixture, "agent.set", on);
    ask_refused(&fixture, "agent.mount.add", mount, "account 'spare'");
    ask_refused(&fixture, "defaults.mount.add", shared, "agent kudu:");
    ask_ok(&fixture, "agent.mount.add", readable);

    /*
     * And a link that arrives after the configuration was read. The two
     * change places in one step: the daemon may still be writing agents'
     * files, and makes a workspace that is not there.
     */
    {
        g_autofree gchar *workspace = clawt_agent_config_get_workspace(
            config_of(&fixture, "oryx"));
        g_autofree gchar *other = g_strconcat(workspace, "-other", NULL);

        g_assert_cmpint(symlink(folder, other), ==, 0);
        g_assert_no_errno(renameat2(AT_FDCWD, other, AT_FDCWD, workspace,
                                    RENAME_EXCHANGE));
        ask_refused(&fixture, "agent.start", "{\"agent\":\"oryx\"}",
                    "account 'spare'");
        g_assert_no_errno(renameat2(AT_FDCWD, other, AT_FDCWD, workspace,
                                    RENAME_EXCHANGE));
        g_assert_cmpint(g_unlink(other), ==, 0);
    }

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
    clawt_store_writer_flush_removals();
    g_assert_cmpint(g_atomic_int_get(&written), ==, 1);
    /* written during the commit, not once it was over */
    g_assert_false(g_file_test(gave_up, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_set_contents(go, "", -1, NULL));

    ask_wait(&fixture, &renaming);
    g_assert_no_error(renaming.error);
    ask_clear(&renaming);
    clawt_store_writer_flush_removals();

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
    clawt_store_writer_flush_removals();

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

static void wait_machines_down(Fixture *fixture);

/* What is left of @word in the names below the state directory. */
static gboolean
state_names(Fixture *fixture, const gchar *where, const gchar *word)
{
    g_autofree gchar *path = g_build_filename(fixture->dir, "state", where,
                                              NULL);
    g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
    const gchar *name;

    while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
        if (strstr(name, word) != NULL)
            return TRUE;

    return FALSE;
}

/*
 * A line the disk had no room for is written to its transcript later, so a
 * rename that copied the file without it would lose it and bring the old
 * conversation back.  It is refused instead, and nothing has moved.
 */
static void
test_a_rename_waits_for_unwritten_lines(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *path = NULL;
    g_autofree gchar *aside = NULL;
    g_autofree gchar *room_id = clawt_room_manager_direct_id("user", "zebra");
    g_autofree gchar *now = NULL;
    g_autofree gchar *text = NULL;
    GLogLevelFlags fatal;

    if (!g_file_test("/dev/full", G_FILE_TEST_EXISTS)) {
        g_test_skip("no /dev/full");
        return;
    }

    fixture_setup(&fixture, ONE_AGENT);
    path = say(&fixture, "kudu", "the aubergine plan");
    clawt_store_writer_flush_removals();
    aside = g_strconcat(path, ".real", NULL);
    g_assert_cmpint(g_rename(path, aside), ==, 0);
    g_assert_cmpint(symlink("/dev/full", path), ==, 0);

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);
    g_free(say(&fixture, "kudu", "the marmalade plan"));
    clawt_store_writer_flush_removals();
    ask_refused(&fixture, "agent.rename", RENAME, "no room to write");
    g_log_set_always_fatal(fatal);
    g_assert_nonnull(agent_of(&fixture, "kudu"));
    g_assert_false(state_names(&fixture, "transcripts", "zebra"));
    g_assert_false(state_names(&fixture, "renames", "kudu.yaml"));

    /* Room again: nobody has to say anything for it to go through. */
    g_assert_cmpint(g_rename(aside, path), ==, 0);
    ask_ok(&fixture, "agent.rename", RENAME);
    clawt_store_writer_flush_removals();

    now = clawt_room_manager_get_transcript_path(
        clawt_daemon_get_rooms(fixture.daemon), room_id);
    g_assert_true(g_file_get_contents(now, &text, NULL, NULL));
    g_assert_cmpuint(clawt_test_count_substrings(text, "the aubergine plan"),
                     ==, 1);
    g_assert_cmpuint(clawt_test_count_substrings(text, "the marmalade plan"),
                     ==, 1);
    g_assert_false(state_names(&fixture, "transcripts", "kudu"));

    fixture_teardown(&fixture);
}

/* ── A rename the daemon did not live to finish (VENTURE #1023) ──── */

static const gchar *cut_step;
static gint cut_after;

static void
cut_here(const gchar *step)
{
    if (strcmp(step, cut_step) == 0 && g_atomic_int_dec_and_test(&cut_after))
        kill(getpid(), SIGKILL);
}

/* The child: a rename on the parent's fleet, killed at the step asked. */
static void
test_a_rename_is_cut(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *podman = NULL;
    Ask ask;

    fixture.dir = g_strdup(g_getenv("CUT_DIR"));
    if (fixture.dir == NULL)
        return;

    fixture.config_path = g_build_filename(fixture.dir, "config.yaml", NULL);
    podman = g_build_filename(fixture.dir, "podman", NULL);
    clawt_daemon_rename_set_podman(podman);
    cut_step = g_getenv("CUT_STEP");
    cut_after = atoi(g_getenv("CUT_AFTER"));
    clawt_daemon_rename_set_step(cut_here);

    fixture_up(&fixture);
    ask_begin(&fixture, &ask, "agent.rename", RENAME);
    ask_wait(&fixture, &ask);
    g_assert_not_reached();
}

static void
wait_for_no_record(Fixture *fixture)
{
    g_autofree gchar *record = g_build_filename(fixture->dir, "state",
                                                "renames", "kudu.yaml", NULL);
    gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    while (g_file_test(record, G_FILE_TEST_EXISTS)) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture->context, TRUE);
    }
    wait_machines_down(fixture);
}

/*
 * Killed at each step, the next start leaves one whole agent: the old one
 * while the configuration still names it, the new one once it does not.
 * And the same rename, or the one back, goes through afterwards.
 */
static void
test_a_cut_rename_is_taken_up(void)
{
    static const struct {
        const gchar *step;
        const gchar *after;
        gboolean     finished;
    } cuts[] = {
        { "container",  "1", FALSE },
        { "move",       "1", FALSE },
        { "move",       "2", FALSE },
        { "transcript", "1", FALSE },
        { "followed",   "1", TRUE },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(cuts); i++) {
        Fixture fixture = { 0 };
        const gchar *id = cuts[i].finished ? "zebra" : "kudu";
        g_autofree gchar *box_name = NULL;
        g_autofree gchar *file = NULL;
        g_autofree gchar *kept = NULL;
        g_autofree gchar *transcript = NULL;
        g_autofree gchar *now = NULL;
        g_autofree gchar *said = NULL;
        g_autofree gchar *name = NULL;
        g_autofree gchar *task_id = NULL;
        g_autofree gchar *tmp = g_strdup(g_getenv("TMPDIR"));
        g_autofree gchar *room_id = clawt_room_manager_direct_id("user", id);
        g_autoptr(GError) error = NULL;

        g_test_message("%s %s", cuts[i].step, cuts[i].after);
        fixture_setup(&fixture, BOXED_AGENT);
        box_name = fake_podman(&fixture, FALSE);
        g_free(put_file(&fixture, "kudu"));
        transcript = say(&fixture, "kudu", "the aubergine plan");
        task_id = g_strdup(clawt_task_get_id(clawt_task_manager_create(
            fixture.daemon->tasks, "user", "kudu", "Measure it", NULL,
            &error)));
        g_assert_no_error(error);
        /* finished, or the next start queues it again: work in a mailbox */
        g_assert_true(clawt_task_manager_complete(fixture.daemon->tasks,
                                                  task_id, "done"));
        ask_ok(&fixture, "control.pause", "{\"agent\":\"kudu\"}");
        fixture_down(&fixture);

        g_setenv("CUT_DIR", fixture.dir, TRUE);
        g_setenv("CUT_STEP", cuts[i].step, TRUE);
        g_setenv("CUT_AFTER", cuts[i].after, TRUE);
        /* what a killed process leaves goes with the fixture */
        g_setenv("TMPDIR", fixture.dir, TRUE);
        g_test_trap_subprocess(
            "/agent-lifecycle/rename/cut-short/subprocess/cut",
            60 * G_USEC_PER_SEC, 0);
        g_unsetenv("CUT_DIR");
        if (tmp != NULL)
            g_setenv("TMPDIR", tmp, TRUE);
        else
            g_unsetenv("TMPDIR");
        g_assert_false(g_test_trap_has_passed());
        g_assert_false(g_test_trap_reached_timeout());
        g_assert_true(state_names(&fixture, "renames", "kudu.yaml"));

        /* and one it was writing when it was killed */
        if (strcmp(cuts[i].step, "transcript") == 0) {
            g_autofree gchar *stray = g_build_filename(
                fixture.dir, "state", "transcripts",
                "dm:user:zebra.ndjson.AB12CD", NULL);

            g_assert_true(g_file_set_contents(stray, "{", -1, NULL));
        }

        fixture_up(&fixture);
        wait_for_no_record(&fixture);

        file = g_build_filename(fixture.dir, "agents", id, "NOTES.org", NULL);
        g_assert_true(g_file_get_contents(file, &kept, NULL, NULL));
        g_assert_cmpstr(kept, ==, "kept\n");
        g_assert_nonnull(agent_of(&fixture, id));
        g_assert_true(clawt_hold_covers(fixture.daemon->hold, id));
        g_assert_cmpstr(clawt_task_get_assignee(clawt_task_manager_get(
            fixture.daemon->tasks, task_id)), ==, id);
        g_assert_true(g_file_get_contents(box_name, &name, NULL, NULL));

        now = clawt_room_manager_get_transcript_path(
            clawt_daemon_get_rooms(fixture.daemon), room_id);
        g_assert_true(g_file_get_contents(now, &said, NULL, NULL));
        g_assert_nonnull(strstr(said, "the aubergine plan"));
        g_assert_cmpuint(recalled(&fixture, "aubergine"), ==, 1);

        if (cuts[i].finished) {
            g_assert_null(agent_of(&fixture, "kudu"));
            g_assert_false(state_names(&fixture, "agents", "kudu"));
            g_assert_false(state_names(&fixture, "transcripts", "kudu"));
            g_assert_nonnull(strstr(said, room_id));
            g_assert_cmpstr(name, ==, "clawt-kudu.before-rename");
            /* another computer now: the box it had is podman's business */
            clawt_agent_config_set_string(config_of(&fixture, "zebra"),
                                          "computer.type", "none");
            ask_ok(&fixture, "agent.rename",
                   "{\"from\":\"zebra\",\"to\":\"kudu\"}");
        } else {
            assert_not_renamed(&fixture, file, transcript, box_name);
            g_assert_false(state_names(&fixture, "agents", "zebra"));
            g_assert_false(state_names(&fixture, "transcripts", "zebra"));
            ask_ok(&fixture, "agent.rename", RENAME);
            g_assert_nonnull(agent_of(&fixture, "zebra"));
        }

        clawt_daemon_rename_set_podman(NULL);
        fixture_teardown(&fixture);
    }
}

/*
 * A stop lets a rename that has begun go through, and the removal of its
 * record with it.  Looked at as soon as the stop is over: a daemon exits
 * then, and what a later turn of the loop would do is never done.
 */
static void
test_a_stop_waits_for_a_rename(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *file = NULL;
    Ask ask;

    fixture_setup(&fixture, ONE_AGENT);
    g_free(put_file(&fixture, "kudu"));
    g_free(say(&fixture, "kudu", "the aubergine plan"));

    clawt_store_writer_push(hold_writer, NULL, NULL);
    ask_begin(&fixture, &ask, "agent.rename", RENAME);
    while (fixture.daemon->renaming == NULL)
        g_main_context_iteration(fixture.context, TRUE);
    clawt_daemon_stop(fixture.daemon);
    g_assert_false(state_names(&fixture, "renames", "kudu"));
    fixture_down(&fixture);
    ask_clear(&ask);

    fixture_up(&fixture);
    file = g_build_filename(fixture.dir, "agents", "zebra", "NOTES.org",
                            NULL);
    g_assert_nonnull(agent_of(&fixture, "zebra"));
    g_assert_null(agent_of(&fixture, "kudu"));
    g_assert_true(g_file_test(file, G_FILE_TEST_EXISTS));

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
    clawt_hold_set_delay_for_testing(fixture.daemon->hold, 200);
    ask_ok(&fixture, "control.pause", "{\"agent\":\"kudu\"}");
    g_assert_true(clawt_hold_covers(fixture.daemon->hold, "kudu"));

    ask_ok(&fixture, "agent.rename", "{\"from\":\"kudu\",\"to\":\"zebra\"}");
    g_assert_true(clawt_hold_covers(fixture.daemon->hold, "zebra"));
    g_assert_false(clawt_hold_covers(fixture.daemon->hold, "kudu"));

    /* The record has a writer of its own, which is not the store's. */
    clawt_hold_flush(fixture.daemon->hold);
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

/* ── A rename, wherever the agent is known ───────────────────────── */


/* Where a store keeps what was said or done, as it was at the time. */
static const gchar *const history[] = {
    "tasks.db.task_journal.what", "revisions.db.revisions.text",
    "transcripts.db.messages.body", NULL
};

/*
 * Whether @text names `kudu`: the word, however it is wrapped.  An id is
 * letters, digits, `-` and `_`, so a neighbour that is none of those ends
 * it.
 */
static gboolean
names_kudu(const gchar *text)
{
    const gchar *at = text;

    while (at != NULL && (at = strstr(at, "kudu")) != NULL) {
        gchar before = at > text ? at[-1] : ' ';
        gchar after = at[4];

        if (!g_ascii_isalnum(before) && before != '_' && before != '-' &&
            !g_ascii_isalnum(after) && after != '_' && after != '-')
            return TRUE;
        at += 4;
    }

    return FALSE;
}

/* Every text cell of @path that names kudu, as `db.table.column: text`. */
static void
scan_database(const gchar *path, GPtrArray *found)
{
    g_autofree gchar *base = g_path_get_basename(path);
    g_autoptr(GPtrArray) tables = g_ptr_array_new_with_free_func(g_free);
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    guint i;

    g_assert_cmpint(sqlite3_open(path, &db), ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_prepare_v2(db,
        "SELECT name FROM sqlite_master WHERE type = 'table'"
        " AND sql NOT LIKE 'CREATE VIRTUAL%' AND name NOT LIKE '%_fts%'",
        -1, &stmt, NULL), ==, SQLITE_OK);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        g_ptr_array_add(tables, g_strdup(
            (const gchar *)sqlite3_column_text(stmt, 0)));
    sqlite3_finalize(stmt);

    for (i = 0; i < tables->len; i++) {
        const gchar *table = g_ptr_array_index(tables, i);
        g_autofree gchar *sql = g_strdup_printf("SELECT * FROM \"%s\"",
                                                table);

        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
            continue;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            gint c;

            for (c = 0; c < sqlite3_column_count(stmt); c++) {
                const gchar *text = sqlite3_column_type(stmt, c) == SQLITE_TEXT
                    ? (const gchar *)sqlite3_column_text(stmt, c) : NULL;

                if (names_kudu(text))
                    g_ptr_array_add(found, g_strdup_printf(
                        "%s.%s.%s: %s", base, table,
                        sqlite3_column_name(stmt, c), text));
            }
        }
        sqlite3_finalize(stmt);
    }

    sqlite3_close(db);
}

/*
 * Everything under @dir that still names kudu: a file called after it, a
 * database cell, or a line of a YAML or JSON file.  Not what is inside a
 * workspace, which is the agent's own to say, nor the event log.
 */
static void
scan_state(const gchar *dir, GPtrArray *found)
{
    g_autoptr(GDir) entries = g_dir_open(dir, 0, NULL);
    const gchar *name;

    while (entries != NULL && (name = g_dir_read_name(entries)) != NULL) {
        g_autofree gchar *path = g_build_filename(dir, name, NULL);

        if (names_kudu(name))
            g_ptr_array_add(found, g_strdup(path));

        if (g_file_test(path, G_FILE_TEST_IS_SYMLINK) ||
            g_strcmp0(name, "events") == 0)
            continue;

        if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
            scan_state(path, found);
        } else if (g_str_has_suffix(name, ".db")) {
            scan_database(path, found);
        } else if (g_str_has_suffix(name, ".json") ||
                   g_str_has_suffix(name, ".yaml") ||
                   g_str_has_suffix(name, ".jsonl")) {
            g_autofree gchar *text = NULL;

            if (g_file_get_contents(path, &text, NULL, NULL) &&
                names_kudu(text))
                g_ptr_array_add(found, g_strdup_printf("%s: %s", path, text));
        }
    }
}

static void
assert_nothing_names_kudu(Fixture *fixture)
{
    g_autoptr(GPtrArray) found = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *state = g_build_filename(fixture->dir, "state", NULL);
    guint left = 0;
    guint i;

    scan_state(state, found);

    for (i = 0; i < found->len; i++) {
        const gchar *line = g_ptr_array_index(found, i);
        guint j;

        for (j = 0; history[j] != NULL; j++)
            if (strstr(line, history[j]) != NULL)
                break;
        if (history[j] != NULL)
            continue;

        g_test_message("still names kudu: %s", line);
        left++;
    }

    g_assert_cmpuint(left, ==, 0);
}

/* One git command in @dir, which must work; its output. */
static gchar *
git_in(const gchar *dir, const gchar *first, ...) G_GNUC_NULL_TERMINATED;

static gchar *
git_in(const gchar *dir, const gchar *first, ...)
{
    g_autoptr(GPtrArray) argv = g_ptr_array_new();
    g_autoptr(GError) error = NULL;
    const gchar *arg;
    gchar *output = NULL;
    g_autofree gchar *errors = NULL;
    gint status = 0;
    va_list list;

    g_ptr_array_add(argv, "git");
    g_ptr_array_add(argv, "-c");
    g_ptr_array_add(argv, "user.name=t");
    g_ptr_array_add(argv, "-c");
    g_ptr_array_add(argv, "user.email=t@example.invalid");
    va_start(list, first);
    for (arg = first; arg != NULL; arg = va_arg(list, const gchar *))
        g_ptr_array_add(argv, (gpointer)arg);
    va_end(list);
    g_ptr_array_add(argv, NULL);

    g_assert_true(g_spawn_sync(dir, (gchar **)argv->pdata, NULL,
                               G_SPAWN_SEARCH_PATH, NULL, NULL, &output,
                               &errors, &status, &error));
    g_assert_no_error(error);
    if (status != 0)
        g_test_message("git %s: %s", first, errors);
    g_assert_cmpint(status, ==, 0);
    return output;
}

static void
put_text(Fixture *fixture, const gchar *relative, const gchar *text)
{
    g_autofree gchar *path = g_build_filename(fixture->dir, relative, NULL);
    g_autofree gchar *dir = g_path_get_dirname(path);

    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/* A question from kudu that oryx has not been handed yet. */
static gchar *
queue_question(Fixture *fixture)
{
    g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new(
        "kudu", "oryx", "Which host?");
    g_autoptr(GError) error = NULL;
    gchar *id;

    clawt_mailbox_item_set_room(item, "dm:kudu:oryx");
    clawt_mailbox_item_set_request_context(item, "dm:kudu:user", "kudu",
                                           NULL);
    clawt_mailbox_item_set_round_chain(item, 1, "eland,kudu,oryx");
    id = clawt_mailbox_post(clawt_agent_get_mailbox(agent_of(fixture,
                                                             "oryx")),
                            item, &error);
    g_assert_no_error(error);
    return id;
}

/*
 * A default fleet, whose workspaces are the state directories, and an
 * agent that every store knows.  All of it is under the new id, in the
 * daemon and in what the next one reads; whatever is added to the daemon
 * that holds an agent's id is caught by the scan once it is given a line
 * here (VENTURE #1020).
 */
static void
test_a_rename_reaches_every_store(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *file = NULL;
    g_autofree gchar *moved = NULL;
    g_autofree gchar *question = NULL;
    g_autofree gchar *room = NULL;
    g_autofree gchar *repo = NULL;
    g_autofree gchar *old_checkout = NULL;
    g_autofree gchar *new_checkout = NULL;
    g_autofree gchar *listed = NULL;
    g_autofree gchar *task_id = NULL;
    g_autofree gchar *old_task = NULL;
    g_autofree gchar *given_id = NULL;
    g_autofree gchar *incident_id = NULL;
    g_autofree gchar *cursor = NULL;
    g_autofree gchar *last_read = NULL;
    g_autofree gchar *helper = NULL;
    ClawtDaemon *daemon;
    ClawtTask *task;
    ClawtIncident *incident;
    gint64 read_at = 0;

    fixture.workspaces = "state/agents";
    fixture_setup(&fixture,
                  "agents:\n  - id: kudu\n    tools:\n"
                  "      ephemeral: true\n  - id: oryx\n"
                  "federation:\n  enabled: true\n");
    daemon = fixture.daemon;
    file = put_file(&fixture, "kudu");
    room = clawt_room_manager_direct_id("user", "zebra");
    g_free(say(&fixture, "kudu", "the aubergine plan"));

    /* conversations: what was read, what was muted, what waits */
    {
        g_autofree gchar *old_room = clawt_room_manager_direct_id("user",
                                                                  "kudu");

        g_assert_true(clawt_read_store_set(daemon->reads, old_room, "m-1",
                                           1234, &error));
    }
    ask_ok(&fixture, "notice.mute", "{\"agent\":\"kudu\"}");
    question = queue_question(&fixture);
    {
        const gchar *const items[] = { question, NULL };

        g_assert_cmpint(clawt_mailbox_turn_open(
            clawt_agent_get_mailbox(agent_of(&fixture, "oryx")),
            "dm:kudu:oryx", items, 0, &error), >, 0);
    }

    /* work: a task with a worktree, held; one long finished; a note */
    repo = g_build_filename(fixture.dir, "repo", NULL);
    old_checkout = g_build_filename(fixture.dir, "state", "agents", "kudu",
                                    "tasks", "t1", NULL);
    new_checkout = g_build_filename(fixture.dir, "state", "agents", "zebra",
                                    "tasks", "t1", NULL);
    g_assert_cmpint(g_mkdir(repo, 0700), ==, 0);
    g_free(git_in(repo, "init", "-q", "-b", "master", NULL));
    g_free(git_in(repo, "commit", "-q", "--allow-empty", "-m", "one", NULL));
    g_free(git_in(repo, "worktree", "add", "-q", "-b", "task/t1",
                  old_checkout, NULL));

    task = clawt_task_manager_create(daemon->tasks, "oryx", "kudu",
                                     "Measure it", NULL, &error);
    g_assert_no_error(error);
    task_id = g_strdup(clawt_task_get_id(task));
    clawt_task_set_checkout(task, repo, old_checkout, "task/t1", "HEAD",
                            CLAWT_CHECKOUT_WORKTREE);
    clawt_task_set_checkout_guest(task,
                                  "/mnt/clawtilla/workspaces/kudu/tasks/t1");
    clawt_task_set_unasked(task, "kudu: which one?");
    clawt_task_manager_save(daemon->tasks, task, NULL);
    clawt_task_manager_add_note(daemon->tasks, task_id, "kudu", "note",
                                "half way", &error);
    g_assert_no_error(error);
    {
        g_autofree gchar *contract =
            clawt_task_assignment_guidance_for(task);
        g_autofree gchar *body = g_strconcat("Measure it", contract, NULL);
        g_autoptr(JsonNode) held = json_from_string(
            "{\"via\":\"delegate\",\"from\":\"oryx\",\"target\":\"kudu\","
            "\"turn_room\":\"dm:kudu:oryx\",\"depth\":1}", NULL);

        json_object_set_string_member(json_node_get_object(held), "body",
                                      body);
        g_assert_true(clawt_task_store_hold_delivery(
            clawt_task_manager_get_store(daemon->tasks), task_id, held,
            &error));
    }
    {
        /* one it gave: held for oryx, as a handoff's is */
        g_autoptr(JsonNode) held = json_from_string(
            "{\"via\":\"router\",\"from\":\"kudu\",\"target\":\"oryx\","
            "\"body\":\"Take this over\",\"composed\":true}", NULL);
        ClawtTask *given = clawt_task_manager_create(
            daemon->tasks, "kudu", "oryx", "Take this over", NULL, &error);

        g_assert_no_error(error);
        given_id = g_strdup(clawt_task_get_id(given));
        g_assert_true(clawt_task_store_hold_delivery(
            clawt_task_manager_get_store(daemon->tasks), given_id, held,
            &error));
    }
    {
        /* in the file and not in memory, as one finished last month is */
        g_autoptr(ClawtTask) gone = clawt_task_new("kudu", "oryx", "Old");

        clawt_task_set_state(gone, CLAWT_TASK_COMPLETED);
        old_task = g_strdup(clawt_task_get_id(gone));
        g_assert_true(clawt_task_store_save(
            clawt_task_manager_get_store(daemon->tasks), gone, NULL,
            &error));
    }

    incident = clawt_incident_desk_raise(daemon->incidents,
                                         CLAWT_INCIDENT_UNSTARTABLE, "kudu",
                                         NULL, NULL, "it would not start");
    g_assert_nonnull(incident);
    incident_id = g_strdup(clawt_incident_get_id(incident));

    /* the rest: inbox, proposals, versions, files kept by its id */
    clawt_inbox_store_set_cursor(daemon->inbox_store, "kudu", "work", "c-9");
    clawt_revisions_record(daemon->revisions, "persona", "kudu/SOUL.org",
                           "calm", "you", NULL, &error);
    g_assert_no_error(error);
    {
        JsonObject *job = json_object_new();

        json_object_set_string_member(job, "agent", "kudu");
        json_object_set_object_member(json_node_get_object(
            daemon->media_jobs), "service:job-1", job);
    }
    put_text(&fixture, "state/browsers/agent.kudu/cookies", "c");
    put_text(&fixture, "state/browsers/shared.kudu2/cookies", "c");
    put_text(&fixture, "state/logins/kudu/0-claude/token", "not-a-token");
    put_text(&fixture, "state/displays/kudu/display.log", "up\n");
    put_text(&fixture, "state/memory-review/kudu.json", "{}");
    put_text(&fixture, "state/saved-steps/kudu.yaml", "steps: []\n");
    put_text(&fixture, "state/office/characters/kudu/sheet.png", "p");

    {
        g_autoptr(ClawtSkillProposal) proposal =
            clawt_skill_proposals_propose(
                daemon->skill_proposals, daemon->skills, "kudu", "release",
                "Use this when cutting a release.",
                "First run make clean all.\n", FALSE,
                "I worked this out twice.", 5, &error);

        g_assert_no_error(error);
        g_assert_nonnull(proposal);
    }
    /* a helper of its own, and what another fleet knows of it */
    {
        g_autoptr(JsonNode) args = json_from_string(
            "{\"description\":\"sorts\"}", NULL);

        daemon->ephemeral_no_start = TRUE;
        helper = clawt_daemon_ephemeral_spawn(
            daemon, "kudu", json_node_get_object(args), &error);
        g_assert_no_error(error);
    }
    {
        ClawtFedPeer *peer = clawt_fed_peer_new("lab", "fleet-1", "a2V5");
        JsonObject *hold = json_object_new();

        g_assert_nonnull(daemon->fed_registry);
        if (peer->overrides == NULL)
            peer->overrides = json_object_new();
        json_object_set_string_member(peer->overrides, "agents",
                                      "!kudu,tag:web");
        g_assert_true(clawt_fed_registry_add(daemon->fed_registry, peer,
                                             &error));
        g_assert_no_error(error);
        json_object_set_string_member(hold, "to", "kudu");
        json_object_set_string_member(hold, "from", "oryx");
        g_hash_table_replace(daemon->fed_holds, g_strdup("fed-hold-1"),
                             hold);
    }

    {
        g_autoptr(ClawtMemory) memory = clawt_memory_new("the aubergine");
        g_autofree gchar *id = clawt_memory_store_add(
            clawt_agent_get_memory(agent_of(&fixture, "kudu")), memory, NULL);

        g_assert_nonnull(id);
    }

    ask_ok(&fixture, "agent.rename", RENAME);
    clawt_store_writer_flush_removals();

    g_assert_cmpstr(clawt_agent_config_get_ephemeral_string(
                        config_of(&fixture, helper), "parent"), ==, "zebra");
    g_assert_cmpstr(json_object_get_string_member(
                        clawt_fed_registry_get(daemon->fed_registry,
                                               "lab")->overrides, "agents"),
                    ==, "!zebra,tag:web");
    g_assert_cmpstr(json_object_get_string_member(
                        g_hash_table_lookup(daemon->fed_holds, "fed-hold-1"),
                        "to"), ==, "zebra");

    g_assert_cmpstr(json_object_get_string_member(
                        json_object_get_object_member(
                            json_node_get_object(daemon->media_jobs),
                            "service:job-1"), "agent"), ==, "zebra");

    /* what it remembers, in the directory only the daemon writes */
    {
        g_autofree gchar *here = clawt_agent_store_dir(daemon->state_dir,
                                                       "zebra");
        g_autofree gchar *there = clawt_agent_store_dir(daemon->state_dir,
                                                        "kudu");
        g_autoptr(GPtrArray) found = clawt_memory_store_search(
            clawt_agent_get_memory(agent_of(&fixture, "zebra")),
            "aubergine", NULL, 5, NULL);

        g_assert_cmpuint(found->len, ==, 1);
        g_assert_true(g_file_test(here, G_FILE_TEST_IS_DIR));
        g_assert_false(g_file_test(there, G_FILE_TEST_EXISTS));
    }

    /* the files, once, and where they were made for nobody else */
    moved = g_build_filename(fixture.dir, "state", "agents", "zebra",
                             "NOTES.org", NULL);
    g_assert_true(g_file_test(moved, G_FILE_TEST_IS_REGULAR));
    g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));

    g_assert_true(clawt_read_store_get(daemon->reads, room, &last_read,
                                       &read_at));
    g_assert_cmpstr(last_read, ==, "m-1");
    g_assert_true(clawt_daemon_notices_is_muted(daemon, "zebra", 1));
    g_assert_false(clawt_daemon_notices_is_muted(daemon, "kudu", 1));

    /* the question, answered in the room that is there now */
    {
        g_autoptr(ClawtMailboxItem) item = clawt_mailbox_lease(
            clawt_agent_get_mailbox(agent_of(&fixture, "oryx")), 0);

        g_assert_nonnull(item);
        g_assert_cmpstr(clawt_mailbox_item_get_from(item), ==, "zebra");
        g_assert_cmpstr(clawt_mailbox_item_get_room(item), ==,
                        "dm:oryx:zebra");
        g_assert_cmpstr(clawt_mailbox_item_get_request_room(item), ==, room);
        g_assert_cmpstr(clawt_mailbox_item_get_request_origin(item), ==,
                        "zebra");
        g_assert_cmpstr(clawt_mailbox_item_get_chain(item), ==,
                        "eland,zebra,oryx");
    }

    /* the work, and the repository it is a worktree of */
    task = clawt_task_manager_get(daemon->tasks, task_id);
    g_assert_cmpstr(clawt_task_get_assignee(task), ==, "zebra");
    g_assert_cmpstr(clawt_task_get_checkout_path(task), ==, new_checkout);
    g_assert_cmpstr(clawt_task_get_checkout_guest(task), ==,
                    "/mnt/clawtilla/workspaces/zebra/tasks/t1");
    g_free(git_in(repo, "worktree", "prune", NULL));
    listed = git_in(repo, "worktree", "list", NULL);
    g_assert_nonnull(strstr(listed, "agents/zebra/tasks/t1"));
    g_free(git_in(new_checkout, "status", NULL));
    {
        g_autoptr(ClawtTask) old = clawt_task_store_get(
            clawt_task_manager_get_store(daemon->tasks), old_task);
        g_autoptr(JsonNode) held = clawt_task_manager_take_delivery(
            daemon->tasks, task_id);
        g_autofree gchar *contract =
            clawt_task_assignment_guidance_for(task);
        JsonObject *delivery;

        g_assert_nonnull(old);
        g_assert_cmpstr(clawt_task_get_origin(old), ==, "zebra");
        g_assert_nonnull(held);
        delivery = json_node_get_object(held);
        g_assert_cmpstr(json_object_get_string_member(delivery, "target"),
                        ==, "zebra");
        g_assert_cmpstr(json_object_get_string_member(delivery, "turn_room"),
                        ==, "dm:oryx:zebra");
        g_assert_true(g_str_has_suffix(
            json_object_get_string_member(delivery, "body"), contract));
    }

    {
        g_autoptr(JsonNode) held = clawt_task_manager_take_delivery(
            daemon->tasks, given_id);
        JsonObject *delivery;

        g_assert_nonnull(held);
        delivery = json_node_get_object(held);
        g_assert_cmpstr(json_object_get_string_member(delivery, "from"), ==,
                        "zebra");
        g_assert_cmpstr(json_object_get_string_member(delivery, "target"),
                        ==, "oryx");
        g_assert_true(json_object_get_boolean_member(delivery, "composed"));
    }

    incident = clawt_incident_desk_get(daemon->incidents, incident_id);
    g_assert_cmpstr(clawt_incident_get_agent(incident), ==, "zebra");
    cursor = clawt_inbox_store_get_cursor(daemon->inbox_store, "zebra",
                                          "work");
    g_assert_cmpstr(cursor, ==, "c-9");

    fixture_down(&fixture);
    clawt_store_writer_flush_removals();
    assert_nothing_names_kudu(&fixture);
    clawt_test_remove_tree(fixture.dir);
    g_free(fixture.dir);
    g_free(fixture.config_path);
}

/* Keeps the writer until told, and never for good. */
static void
hold_writer_until(gpointer data)
{
    gint *let_go = data;
    gint64 until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    while (!g_atomic_int_get(let_go) && g_get_monotonic_time() < until)
        g_usleep(1000);
}

/*
 * A peer that is answering answers in the room it was asked in, so the
 * rename waits for it; and one that is asked meanwhile is handed the
 * question once the room has its new id, so its answer has a room to go
 * to (VENTURE #1020).
 */
static void
test_a_rename_waits_for_a_peers_answer(void)
{
    Fixture fixture = { 0 };
    Ask renaming;
    g_autoptr(GError) error = NULL;
    g_autoptr(GSocket) near_end = NULL;
    g_autoptr(GSocket) far_end = NULL;
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(ClawtLink) link = NULL;
    g_autoptr(GString) heard = g_string_new(NULL);
    g_autofree gchar *question = NULL;
    ClawtMailbox *mailbox;
    ClawtMailboxRouter *router;
    const gchar *items[] = { "m-0", NULL };
    gint sockets[2];
    gint let_go = 0;
    gint64 turn;
    gint64 until;

    fixture_setup(&fixture, ONE_AGENT);
    router = fixture.daemon->router;
    mailbox = clawt_agent_get_mailbox(agent_of(&fixture, "oryx"));
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
    near_end = g_socket_new_from_fd(sockets[0], NULL);
    far_end = g_socket_new_from_fd(sockets[1], NULL);
    g_socket_set_blocking(far_end, FALSE);
    connection = g_socket_connection_factory_create_connection(near_end);
    link = clawt_link_new(connection);
    clawt_agent_set_link(agent_of(&fixture, "oryx"), link);

    turn = clawt_mailbox_turn_open(mailbox, "dm:kudu:oryx", items, 0, &error);
    g_assert_no_error(error);
    ask_refused(&fixture, "agent.rename", RENAME, "still answering");
    g_assert_nonnull(config_of(&fixture, "kudu"));
    g_assert_true(clawt_mailbox_turn_close(mailbox, turn, &error));
    g_assert_no_error(error);

    clawt_store_writer_push(hold_writer_until, &let_go, NULL);
    ask_begin(&fixture, &renaming, "agent.rename", RENAME);
    until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
    while (fixture.daemon->renaming == NULL ||
           !g_hash_table_contains(fixture.daemon->renaming, "kudu")) {
        g_assert_cmpint(g_get_monotonic_time(), <, until);
        g_main_context_iteration(fixture.context, FALSE);
    }
    question = queue_question(&fixture);
    clawt_mailbox_router_drain(router, "oryx");
    while (g_main_context_iteration(fixture.context, FALSE))
        ;
    g_assert_false(renaming.done);
    g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);
    g_atomic_int_set(&let_go, 1);

    ask_wait(&fixture, &renaming);
    g_assert_no_error(renaming.error);
    ask_clear(&renaming);

    until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
    while (strstr(heard->str, "Which host?") == NULL) {
        gchar buffer[4096];
        gssize got = g_socket_receive(far_end, buffer, sizeof buffer, NULL,
                                      NULL);

        if (got > 0)
            g_string_append_len(heard, buffer, got);
        g_assert_cmpint(g_get_monotonic_time(), <, until);
        g_main_context_iteration(fixture.context, FALSE);
        g_usleep(1000);
    }
    g_assert_nonnull(strstr(heard->str, "dm:oryx:zebra"));
    g_assert_null(strstr(heard->str, "dm:kudu:oryx"));

    clawt_agent_set_link(agent_of(&fixture, "oryx"), NULL);
    fixture_teardown(&fixture);
}

/*
 * `workspace:` with nothing after it is no workspace of the agent's own:
 * the files go with it.  And the one directory is one move when the two
 * roots are spelled two ways, as /home and /var/home are.
 */
static void
test_a_rename_moves_an_unnamed_workspace(void)
{
    static const struct {
        const gchar *agents;
        const gchar *workspaces;
    } rows[] = {
        { "agents:\n  - id: kudu\n    workspace:\n  - id: oryx\n", NULL },
        { "agents:\n  - id: kudu\n    workspace: \"\"\n  - id: oryx\n",
          NULL },
        { ONE_AGENT, "link/agents" },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(rows); i++) {
        Fixture fixture = { 0 };
        g_autofree gchar *file = NULL;
        g_autofree gchar *moved = NULL;

        fixture.workspaces = rows[i].workspaces;
        fixture.before = rows[i].workspaces != NULL ? "link" : NULL;
        fixture_setup(&fixture, rows[i].agents);
        file = put_file(&fixture, "kudu");

        ask_ok(&fixture, "agent.rename", RENAME);
        moved = g_build_filename(
            fixture.dir,
            rows[i].workspaces != NULL ? rows[i].workspaces : "agents",
            "zebra", "NOTES.org", NULL);
        g_assert_true(g_file_test(moved, G_FILE_TEST_IS_REGULAR));
        g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));

        fixture_teardown(&fixture);
    }
}

/*
 * An id no new agent could have is not one to rename to: the sender names
 * the routing keys on, and a room's (VENTURE #1019).
 */
static void
test_a_rename_to_a_taken_id_is_refused(void)
{
    static const struct {
        const gchar *to;
        const gchar *why;
    } rows[] = {
        { "user", "reserved" },
        { "clawtilla", "reserved" },
        { "standup", "room" },
        { "oryx", "already" },
        { "a/b", "letters" },
    };
    Fixture fixture = { 0 };
    g_autofree gchar *file = NULL;
    guint i;

    fixture_setup(&fixture, ONE_AGENT
                  "rooms:\n  - id: standup\n    members: [kudu, oryx]\n");
    file = put_file(&fixture, "kudu");

    for (i = 0; i < G_N_ELEMENTS(rows); i++) {
        g_autofree gchar *json = g_strdup_printf(
            "{\"from\":\"kudu\",\"to\":\"%s\"}", rows[i].to);

        ask_refused(&fixture, "agent.rename", json, rows[i].why);
        g_assert_nonnull(config_of(&fixture, "kudu"));
        g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));
    }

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
    g_free(started->error);    /* of a start before, told to the same */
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

    /*
     * The two starts finish in either order: what the first one leaves
     * is only there to see once it has said that it was stopped.
     */
    while (!started.called)
        g_main_context_iteration(fixture.context, TRUE);
    g_assert_nonnull(started.error);
    wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STARTING);

    path = clawt_config_agent_socket_path(
        clawt_daemon_get_config(fixture.daemon), "kudu");
    g_assert_true(clawt_ipc_server_has_agent_socket(
        fixture.daemon->ipc_server, "kudu", path));
    g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));

    g_free(started.error);
    fixture_teardown(&fixture);
}

/*
 * The same with a bind that takes a second, so that the start it belongs
 * to ends last (VENTURE #1138).  Stopped once or twice over, whoever is
 * started last has the socket by the time its process is, and what an
 * earlier start leaves does not take it away.  With no start after the
 * stop there is no socket, and no file of one.
 */
static void
test_a_slow_bind_is_waited_for(void)
{
    static const guint restarts[] = { 1, 2, 0 };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(restarts); i++) {
        Fixture fixture = { 0 };
        Started first = { 0 };
        Started last = { 0 };
        g_autofree gchar *path = NULL;
        guint n;

        fixture_setup(&fixture, SLOW_AGENT);
        path = clawt_config_agent_socket_path(
            clawt_daemon_get_config(fixture.daemon), "kudu");

        clawt_daemon_start_set_next_bind_delay(1000);
        clawt_daemon_start_agent_then(fixture.daemon, "kudu", on_started,
                                      &first, NULL);
        for (n = 0; n < restarts[i]; n++) {
            clawt_daemon_stop_agent(fixture.daemon, "kudu", TRUE);
            clawt_daemon_start_agent_then(fixture.daemon, "kudu", on_started,
                                          &last, NULL);
        }

        if (restarts[i] == 0) {
            clawt_daemon_stop_agent(fixture.daemon, "kudu", TRUE);
            while (!first.called)
                g_main_context_iteration(fixture.context, TRUE);
            g_assert_false(clawt_ipc_server_has_agent_socket(
                fixture.daemon->ipc_server, "kudu", path));
            g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
        } else {
            wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STARTING);
            g_assert_true(clawt_ipc_server_has_agent_socket(
                fixture.daemon->ipc_server, "kudu", path));
            while (!first.called || !last.called ||
                   clawt_daemon_start_pending(fixture.daemon, "kudu"))
                g_main_context_iteration(fixture.context, TRUE);
            g_assert_true(clawt_ipc_server_has_agent_socket(
                fixture.daemon->ipc_server, "kudu", path));
            g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));
        }

        g_assert_nonnull(first.error);
        g_assert_nonnull(strstr(first.error, "stopped before it had started"));
        g_free(first.error);
        g_free(last.error);
        fixture_teardown(&fixture);
    }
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
    /* its last turn is read on a worker first */
    while (!clawt_daemon_idle_is_asleep(fixture.daemon, "kudu"))
        g_main_context_iteration(fixture.context, TRUE);
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 0);

    ask_ok(&fixture, "msg.send",
           "{\"target\":\"kudu\",\"body\":\"are you there?\"}");
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 0);
    /* its process is ending first, and the message has come already */
    while (clawt_daemon_stop_underway(fixture.daemon, "kudu"))
        g_main_context_iteration(fixture.context, TRUE);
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

/*
 * A reset leaves the machine up for the start that follows.  Stopped
 * while its files are being cleared, the agent has no process left, and
 * its machine goes all the same.
 */
static void
test_a_stop_during_a_reset_takes_the_machine(void)
{
    Fixture fixture = { 0 };
    g_autoptr(TestBox) box = NULL;
    Ask reset;

    fixture_setup(&fixture, "agents:\n  - id: kudu\n" SLOW_RUNTIME);
    box = give_box(&fixture, "kudu", 0);
    start_now(&fixture, "kudu");
    fixture.daemon->reset_delay_ms = HELD_MS;

    ask_begin(&fixture, &reset, "agent.reset", "{\"agent\":\"kudu\"}");
    wait_for_state(&fixture, "kudu", CLAWT_AGENT_STATE_STOPPED);
    while (g_main_context_iteration(fixture.context, FALSE))
        ;
    g_assert_false(reset.done);
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 0);
    ask_ok(&fixture, "agent.stop", "{\"agent\":\"kudu\"}");
    g_assert_cmpint(g_atomic_int_get(&box->stops), ==, 1);

    ask_wait(&fixture, &reset);
    g_assert_no_error(reset.error);
    g_assert_false(json_object_get_boolean_member(
        json_node_get_object(reset.reply), "restarted"));
    ask_clear(&reset);
    g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "kudu")), ==,
                    CLAWT_AGENT_STATE_STOPPED);
    g_assert_cmpint(clawt_computer_get_state(CLAWT_COMPUTER(box)), !=,
                    CLAWT_COMPUTER_STATE_RUNNING);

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

static gint64
figure(JsonNode *reply, const gchar *part, const gchar *name)
{
    return json_object_get_int_member(
        json_object_get_object_member(
            clawt_ipc_frame_get_payload(reply), part), name);
}

/*
 * What a removed helper spent stays spent (VENTURE #1023): the fleet's
 * total, the task it was for, the ledger's line, and the day's cap as the
 * running daemon holds it.  What it was told does not.
 */
static void
test_a_reaped_helper_has_spent(void)
{
    static const gchar *const kinds[] = { "agent.reap", "agent.remove" };
    Fixture fixture = { 0 };
    guint i;

    fixture_setup(&fixture,
                  "orchestration:\n  daily_fleet_budget_micros: 100\n"
                  "agents:\n  - id: kudu\n    tools:\n"
                  "      ephemeral: true\n");
    fixture.daemon->ephemeral_no_start = TRUE;

    for (i = 0; i < G_N_ELEMENTS(kinds); i++) {
        g_autoptr(JsonNode) args = json_from_string(
            "{\"description\":\"reads the logs\"}", NULL);
        g_autoptr(GHashTable) ids = g_hash_table_new(g_str_hash, g_str_equal);
        g_autoptr(GHashTable) spend = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, NULL);
        g_autoptr(GPtrArray) dirs = NULL;
        g_autoptr(ClawtUsageOrigin) origin = NULL;
        g_autoptr(LcDatabase) db = NULL;
        g_autoptr(JsonNode) before = NULL;
        g_autoptr(JsonNode) after = NULL;
        g_autoptr(JsonNode) ledger = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree gchar *child = NULL;
        g_autofree gchar *json = NULL;
        g_autofree gchar *state = NULL;
        g_autofree gchar *sessions = NULL;
        g_autofree gchar *path = NULL;
        g_autofree gchar *text = NULL;
        g_autofree gchar *line = NULL;
        g_autofree gchar *tags = NULL;
        gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

        child = clawt_daemon_ephemeral_spawn(fixture.daemon, "kudu",
                                             json_node_get_object(args),
                                             &error);
        g_assert_no_error(error);
        state = clawt_config_agent_state_dir(fixture.daemon->config, child);
        path = clawt_usage_database_path(state);
        sessions = g_path_get_dirname(path);
        g_assert_cmpint(g_mkdir_with_parents(sessions, 0700), ==, 0);
        db = LC_DATABASE(lc_sqlite_database_new());
        g_assert_true(lc_database_open(db, path, &error));
        g_assert_true(lc_database_add_token_usage(
            db, "s", "clawtilla", "r", "test", "test", 5, 7, 60,
            g_get_real_time() / G_USEC_PER_SEC, &error));
        lc_database_close(db);
        origin = clawt_usage_origin_new(CLAWT_USAGE_ORIGIN_AGENT, "kudu");
        origin->task_id = g_strdup("t-1");
        tags = clawt_usage_ledger_path_beside(path);
        g_assert_true(clawt_usage_ledger_record(tags, 1, 1, "r", origin,
                                                &error));
        g_assert_no_error(error);

        before = handle(&fixture, "usage.summary", "{\"days\":2}");
        g_assert_cmpint(figure(before, "total", "cost_micros"), ==,
                        60 * (i + 1));

        json = g_strdup_printf("{\"agent\":\"%s\",\"force\":true%s}", child,
                               i == 0 ? "" : ",\"remove_files\":true");
        ask_ok(&fixture, kinds[i], json);
        clawt_store_writer_flush_removals();
        g_assert_false(g_file_test(state, G_FILE_TEST_EXISTS));

        after = handle(&fixture, "usage.summary", "{\"days\":2}");
        g_assert_cmpint(figure(after, "total", "cost_micros"), ==,
                        60 * (i + 1));
        g_assert_cmpint(figure(after, "removed", "cost_micros"), ==,
                        60 * (i + 1));
        line = clawt_usage_fleet_summary(clawt_ipc_frame_get_payload(after));
        g_assert_nonnull(strstr(line, "by agents since removed"));

        ledger = handle(&fixture, "usage.ledger", "{\"by\":\"agent\"}");
        text = json_to_string(ledger, FALSE);
        g_assert_nonnull(strstr(text, child));

        dirs = clawt_daemon_agent_state_dirs(fixture.daemon);
        clawt_usage_spent_append(fixture.daemon->state_dir, dirs, 0);
        g_hash_table_add(ids, (gpointer)"t-1");
        g_assert_true(clawt_usage_agents_task_spend(dirs, ids, spend,
                                                    &error));
        g_assert_cmpint(GPOINTER_TO_SIZE(g_hash_table_lookup(spend, "t-1")),
                        ==, 60 * (i + 1));

        /* the figure the daemon keeps, once its read has landed */
        while (i == 1 &&
               clawt_mailbox_router_send_to(fixture.daemon->router, "user",
                                            "kudu", "go on", NULL, 0,
                                            &error) >= 0) {
            g_assert_cmpint(g_get_monotonic_time(), <, deadline);
            g_main_context_iteration(fixture.context, TRUE);
        }
        if (i == 1)
            g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT);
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
    g_autofree gchar *data = NULL;
    g_autofree gchar *runtime = NULL;
    gint status;

    clawt_test_obey_file_modes(argv);

    data = g_dir_make_tmp("clawt-lifecycle-data-XXXXXX", NULL);
    runtime = g_build_filename(data, "run", NULL);
    g_setenv("XDG_DATA_HOME", data, TRUE);
    /* a qemu guest's control socket, removed with the guest */
    g_assert_cmpint(g_mkdir(runtime, 0700), ==, 0);
    g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);
    clawt_test_init(&argc, &argv);
    /* a refused save and a reload over one warn, which is the case here */
    g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);

    g_test_add_func("/agent-lifecycle/remove/refused-destroys-nothing",
                    test_a_refused_removal_destroys_nothing);
    g_test_add_func("/agent-lifecycle/remove/long-is-nobodys-wait",
                    test_a_long_removal_is_waited_for_by_nobody);
    /* clawt-test: serial /agent-lifecycle/commands/keep-the-loop */
    g_test_add_func("/agent-lifecycle/commands/keep-the-loop",
                    test_reading_commands_keeps_the_loop);
    g_test_add_func("/agent-lifecycle/remove/finished-by-the-next-start",
                    test_a_cut_short_removal_is_finished);
    g_test_add_func("/agent-lifecycle/remove/not-on-a-guess",
                    test_a_removal_is_not_finished_on_a_guess);
    g_test_add_func("/agent-lifecycle/remove/left-stays-on-the-record",
                    test_what_is_left_stays_on_the_record);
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
    g_test_add_func("/agent-lifecycle/rename/waits-for-unwritten-lines",
                    test_a_rename_waits_for_unwritten_lines);
    g_test_add_func("/agent-lifecycle/rename/cut-short",
                    test_a_cut_rename_is_taken_up);
    g_test_add_func("/agent-lifecycle/rename/cut-short/subprocess/cut",
                    test_a_rename_is_cut);
    g_test_add_func("/agent-lifecycle/rename/a-stop-waits",
                    test_a_stop_waits_for_a_rename);
    g_test_add_func("/agent-lifecycle/rename/keeps-the-hold",
                    test_a_rename_keeps_the_hold);
    g_test_add_func("/agent-lifecycle/rename/moves-its-handoffs",
                    test_a_rename_moves_its_handoffs);
    g_test_add_func("/agent-lifecycle/rename/reaches-every-store",
                    test_a_rename_reaches_every_store);
    g_test_add_func("/agent-lifecycle/rename/waits-for-a-peers-answer",
                    test_a_rename_waits_for_a_peers_answer);
    g_test_add_func("/agent-lifecycle/rename/moves-an-unnamed-workspace",
                    test_a_rename_moves_an_unnamed_workspace);
    g_test_add_func("/agent-lifecycle/rename/to-a-taken-id-is-refused",
                    test_a_rename_to_a_taken_id_is_refused);
    g_test_add_func("/agent-lifecycle/rename/moves-its-decisions",
                    test_a_rename_moves_its_decisions);
    g_test_add_func("/agent-lifecycle/stop/reaches-a-start-on-its-way",
                    test_a_stop_reaches_a_start_on_its_way);
    g_test_add_func("/agent-lifecycle/rename/takes-what-was-said",
                    test_a_rename_takes_what_was_said);
    g_test_add_func("/agent-lifecycle/restart/keeps-the-socket",
                    test_a_restart_keeps_the_socket);
    g_test_add_func("/agent-lifecycle/restart/slow-bind-is-waited-for",
                    test_a_slow_bind_is_waited_for);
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
    g_test_add_func("/agent-lifecycle/machine/a-stop-during-a-reset",
                    test_a_stop_during_a_reset_takes_the_machine);
    g_test_add_func("/agent-lifecycle/machine/a-stopping-daemon-waits",
                    test_a_stopping_daemon_waits_for_the_machine);
    g_test_add_func("/agent-lifecycle/reap/has-spent",
                    test_a_reaped_helper_has_spent);
    g_test_add_func("/agent-lifecycle/reap/takes-its-container",
                    test_a_reaped_helper_takes_its_container);
    g_test_add_func("/agent-lifecycle/helper/has-its-own-container-name",
                    test_a_helper_has_its_own_container_name);
    g_test_add_func("/agent-lifecycle/skill-test/stops-its-machine",
                    test_a_skill_test_stops_its_machine);
    g_test_add_func("/agent-lifecycle/confined/files-are-apart",
                    test_a_confined_agents_files_are_apart);
    g_test_add_func("/agent-lifecycle/confined/a-login-in-reach-is-refused",
                    test_a_login_in_reach_is_refused);
    g_test_add_func("/agent-lifecycle/daemon/a-failed-start-lets-go",
                    test_a_failed_start_lets_go);

    status = g_test_run();
    clawt_test_remove_tree(data);
    return status;
}
