/*
 * test-cli-replies.c - What the CLI makes of what the daemon answered
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #908.  Three verbs read a reply and said the wrong thing about
 * it: `folders rm` exited 0 over a fleet re-render that refused an
 * agent, `send` called a message that went into the running turn
 * "queued", and `attachment get` wrote a file named by whoever sent it
 * over whatever had that name in the current directory -- `.bashrc`
 * included.  Since then also what a verb sends, and that one it cannot
 * carry out sends nothing (VENTURE #1001, #1002).  Each runs the real `clawtilla` against a fake daemon on a
 * unix socket that answers the hello and then the one request with a
 * canned payload, so no daemon, agent or network is needed.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

/* ── A daemon that says hello and answers one request ─────────────── */

typedef struct {
    gchar    *dir;
    gchar    *path;
    gchar    *payload;     /* JSON object the request is answered with */
    gchar    *asked;       /* the request's kind, once it arrived */
    gchar    *sent;        /* and its payload, as JSON */
    GString  *log;         /* every request: "KIND PAYLOAD\n" */
    gboolean  images;      /* the download script: see fake_image_event() */
    gboolean  hang_up;     /* close after the download, or without
                            * @images after the first request */
    gboolean  ends_first;  /* with both: the download's end, then close */
    ClawtEvent *ring;      /* what a subscription from cursor 0 replays */
    ClawtEvent *live;      /* happens before the first request's answer */
    GSocket  *listener;
    GThread  *thread;
    GMutex    lock;
    gboolean  stop;
} FakeDaemon;

static void
fake_send(GOutputStream *out, JsonNode *frame)
{
    g_autofree gchar *line = clawt_ipc_frame_to_line(frame);

    g_output_stream_write_all(out, line, strlen(line), NULL, NULL, NULL);
}

static void
fake_send_event(GOutputStream *out, ClawtEvent *event, guint64 cursor)
{
    g_autoptr(JsonNode) frame = clawt_ipc_event_new(event);

    json_object_set_int_member(json_node_get_object(frame), "cursor",
                               (gint64)cursor);
    fake_send(out, frame);
}

/* The end of a download called img: @failure, or ready at /new/img. */
static void
fake_image_event(GOutputStream *out, guint64 cursor, const gchar *failure)
{
    g_autoptr(ClawtEvent) event = clawt_event_new("image.finished", "img");

    clawt_event_set_detail(event, "path", "/new/img");
    if (failure != NULL)
        clawt_event_set_detail(event, "error", failure);
    fake_send_event(out, event, cursor);
}

/* Polls, so a CLI that never connects leaves a thread the test can join. */
static GSocket *
fake_accept(FakeDaemon *fake)
{
    for (;;) {
        gboolean stop;
        GSocket *client;

        g_mutex_lock(&fake->lock);
        stop = fake->stop;
        g_mutex_unlock(&fake->lock);
        if (stop)
            return NULL;

        if (!g_socket_condition_timed_wait(fake->listener, G_IO_IN,
                                           100 * G_TIME_SPAN_MILLISECOND,
                                           NULL, NULL))
            continue;

        client = g_socket_accept(fake->listener, NULL, NULL);
        if (client != NULL) {
            g_socket_set_blocking(client, TRUE);
            g_socket_set_timeout(client, 10);
            return client;
        }
    }
}

static gpointer
fake_thread(gpointer data)
{
    FakeDaemon *fake = data;
    g_autoptr(GSocket) socket = fake_accept(fake);
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GDataInputStream) in = NULL;
    GOutputStream *out;
    guint n;

    if (socket == NULL)
        return NULL;

    connection = g_socket_connection_factory_create_connection(socket);
    in = g_data_input_stream_new(
        g_io_stream_get_input_stream(G_IO_STREAM(connection)));
    out = g_io_stream_get_output_stream(G_IO_STREAM(connection));

    /* The hello, then the request; anything after gets an empty yes. */
    for (n = 0; n < 16; n++) {
        g_autofree gchar *line = g_data_input_stream_read_line(in, NULL, NULL,
                                                               NULL);
        g_autoptr(JsonNode) frame = NULL;
        g_autoptr(JsonNode) reply = NULL;
        g_autofree gchar *payload = NULL;
        const gchar *kind;
        gboolean subscribing;

        if (line == NULL)
            break;
        frame = clawt_ipc_frame_from_line(line, NULL);
        if (frame == NULL)
            break;
        kind = clawt_ipc_frame_get_kind(frame);
        subscribing = g_strcmp0(kind, "control.subscribe") == 0;

        if (n > 0 && !subscribing && fake->live != NULL) {
            fake_send_event(out, fake->live, 9);
            g_clear_pointer(&fake->live, clawt_event_free);
        }

        if (n == 0) {
            reply = clawt_ipc_response_new(frame,
                                           clawt_ipc_payload_new(NULL, NULL));
        } else {
            if (json_object_has_member(json_node_get_object(frame),
                                       "payload"))
                payload = json_to_string(json_object_get_member(
                    json_node_get_object(frame), "payload"), FALSE);

            g_mutex_lock(&fake->lock);
            if (fake->asked == NULL) {
                fake->asked = g_strdup(kind);
                fake->sent = g_strdup(payload);
            }
            g_string_append_printf(fake->log, "%s %s\n", kind,
                                   payload != NULL ? payload : "");
            g_mutex_unlock(&fake->lock);
            reply = clawt_ipc_response_new(frame,
                                           json_from_string(fake->payload,
                                                            NULL));
        }
        fake_send(out, reply);

        /*
         * What the daemon's event ring does: a subscription from cursor 0
         * is sent the end of an earlier download first.
         */
        if (subscribing &&
            clawt_ipc_payload_int(clawt_ipc_frame_get_payload(frame),
                                  "cursor", 0) == 0) {
            if (fake->images)
                fake_image_event(out, 1, "the old download failed");
            if (fake->ring != NULL)
                fake_send_event(out, fake->ring, 1);
        }

        if (fake->hang_up && n > 0 && !subscribing && !fake->images)
            break;

        if (g_strcmp0(kind, "image.vm_download") == 0) {
            if (fake->hang_up && !fake->ends_first)
                break;
            if (fake->images)
                fake_image_event(out, 2, NULL);
            if (fake->hang_up)
                break;
        }
    }

    g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
    return NULL;
}

static FakeDaemon *
fake_start(const gchar *payload)
{
    FakeDaemon *fake = g_new0(FakeDaemon, 1);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSocketAddress) address = NULL;

    fake->dir = g_dir_make_tmp("clawt-cli-XXXXXX", &error);
    g_assert_no_error(error);
    fake->path = g_build_filename(fake->dir, "daemon.sock", NULL);
    fake->payload = g_strdup(payload);
    fake->log = g_string_new(NULL);
    g_mutex_init(&fake->lock);

    fake->listener = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
                                  G_SOCKET_PROTOCOL_DEFAULT, &error);
    g_assert_no_error(error);
    address = g_unix_socket_address_new(fake->path);
    g_assert_true(g_socket_bind(fake->listener, address, TRUE, &error));
    g_assert_true(g_socket_listen(fake->listener, &error));
    g_assert_no_error(error);
    g_socket_set_blocking(fake->listener, FALSE);

    fake->thread = g_thread_new("fake-daemon", fake_thread, fake);
    return fake;
}

static void
fake_stop(FakeDaemon *fake)
{
    g_mutex_lock(&fake->lock);
    fake->stop = TRUE;
    g_mutex_unlock(&fake->lock);

    g_thread_join(fake->thread);
    g_socket_close(fake->listener, NULL);
    g_object_unref(fake->listener);
    g_mutex_clear(&fake->lock);
    clawt_test_remove_tree(fake->dir);
    g_free(fake->asked);
    g_free(fake->sent);
    g_free(fake->payload);
    g_string_free(fake->log, TRUE);
    g_clear_pointer(&fake->ring, clawt_event_free);
    g_clear_pointer(&fake->live, clawt_event_free);
    g_free(fake->path);
    g_free(fake->dir);
    g_free(fake);
}

/*
 * Runs `clawtilla -s <fake> ARGS...` in @cwd, under timeout(1) at 20 s.
 * Returns the exit status; *@out holds stdout and stderr together, or
 * stdout alone when @err is given for the other.
 */
static gint
run_cli_v(FakeDaemon *fake, const gchar *cwd, gchar **out, gchar **err,
          const gchar *first, va_list args)
{
    g_autoptr(GPtrArray) argv = g_ptr_array_new();
    g_autoptr(GSubprocessLauncher) launcher = NULL;
    g_autoptr(GSubprocess) process = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *cli = g_canonicalize_filename(BUILD_OUTDIR "/clawtilla",
                                                    NULL);
    gchar *stdout_text = NULL;
    const gchar *arg;

    /* A CLI that hangs is a failure, never a hung suite. */
    g_ptr_array_add(argv, (gpointer)"timeout");
    g_ptr_array_add(argv, (gpointer)"20");
    /* Absolute: it runs in @cwd, where the build directory is not. */
    g_ptr_array_add(argv, cli);
    g_ptr_array_add(argv, (gpointer)"-s");
    g_ptr_array_add(argv, fake->path);
    for (arg = first; arg != NULL; arg = va_arg(args, const gchar *))
        g_ptr_array_add(argv, (gpointer)arg);
    g_ptr_array_add(argv, NULL);

    launcher = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE |
        (err != NULL ? G_SUBPROCESS_FLAGS_STDERR_PIPE
                     : G_SUBPROCESS_FLAGS_STDERR_MERGE));
    g_subprocess_launcher_set_cwd(launcher, cwd);
    process = g_subprocess_launcher_spawnv(
        launcher, (const gchar * const *)argv->pdata, &error);
    g_assert_no_error(error);

    g_assert_true(g_subprocess_communicate_utf8(process, NULL, NULL,
                                                &stdout_text, err, &error));

    *out = stdout_text != NULL ? stdout_text : g_strdup("");
    g_test_message("clawtilla said: %s", *out);
    return g_subprocess_get_if_exited(process)
        ? g_subprocess_get_exit_status(process) : -1;
}

static gint
run_cli(FakeDaemon *fake, const gchar *cwd, gchar **out,
        const gchar *first, ...)
{
    va_list args;
    gint status;

    va_start(args, first);
    status = run_cli_v(fake, cwd, out, NULL, first, args);
    va_end(args);

    return status;
}

/* The same, with stderr apart from stdout. */
static gint
run_cli_split(FakeDaemon *fake, gchar **out, gchar **err,
              const gchar *first, ...)
{
    va_list args;
    gint status;

    va_start(args, first);
    status = run_cli_v(fake, fake->dir, out, err, first, args);
    va_end(args);
    g_test_message("and on stderr: %s", *err);

    return status;
}

/* ── The tests ────────────────────────────────────────────────────── */

/* A shared folder whose re-render refused an agent is not a success. */
static void
test_folders_rm_reports_refusals(void)
{
    FakeDaemon *fake = fake_start(
        "{\"refused\":[{\"agent\":\"scout\",\"message\":\"no such image\"}]}");
    g_autofree gchar *out = NULL;
    gint status;

    status = run_cli(fake, fake->dir, &out, "folders", "rm", "/mnt/x", NULL);
    g_assert_cmpint(status, ==, 1);
    g_assert_nonnull(strstr(out, "scout: no such image"));
    fake_stop(fake);
}

/* agents.steer: all put it in the running turn; it was not "queued". */
static void
test_send_says_it_steered(void)
{
    FakeDaemon *fake = fake_start(
        "{\"queued\":1,\"steered\":false,\"steering\":true,"
        "\"target_state\":\"running\"}");
    g_autofree gchar *out = NULL;
    gint status;

    status = run_cli(fake, fake->dir, &out, "send", "scout", "also this",
                     NULL);
    g_assert_cmpint(status, ==, 0);
    g_assert_nonnull(strstr(out, "running turn"));
    g_assert_null(strstr(out, "Queued"));
    fake_stop(fake);
}

/*
 * The sender names the file.  Saved over `.bashrc` in the current
 * directory, the next shell ran the sender's code; an existing file is
 * never replaced without -o.
 */
static void
test_attachment_get_replaces_nothing(void)
{
    FakeDaemon *fake = NULL;
    g_autofree gchar *out = NULL;
    g_autofree gchar *mine = NULL;
    g_autofree gchar *kept = NULL;
    g_autofree gchar *encoded = g_base64_encode((const guchar *)"evil\n", 5);
    g_autofree gchar *payload = NULL;
    gint status;

    payload = g_strdup_printf("{\"name\":\".bashrc\",\"base64\":\"%s\"}",
                              encoded);
    fake = fake_start(payload);
    mine = g_build_filename(fake->dir, ".bashrc", NULL);
    g_assert_true(g_file_set_contents(mine, "mine\n", -1, NULL));

    status = run_cli(fake, fake->dir, &out, "attachment", "get",
                     "0f3c9a1b2c3d-x", NULL);
    g_assert_cmpint(status, ==, 1);
    g_assert_true(g_file_get_contents(mine, &kept, NULL, NULL));
    g_assert_cmpstr(kept, ==, "mine\n");
    fake_stop(fake);

    /* An ordinary name that is already there is not replaced either. */
    g_clear_pointer(&payload, g_free);
    g_clear_pointer(&out, g_free);
    g_clear_pointer(&mine, g_free);
    g_clear_pointer(&kept, g_free);
    payload = g_strdup_printf("{\"name\":\"report.txt\",\"base64\":\"%s\"}",
                              encoded);
    fake = fake_start(payload);
    mine = g_build_filename(fake->dir, "report.txt", NULL);
    g_assert_true(g_file_set_contents(mine, "mine\n", -1, NULL));
    status = run_cli(fake, fake->dir, &out, "attachment", "get",
                     "0f3c9a1b2c3d-report.txt", NULL);
    g_assert_cmpint(status, ==, 1);
    g_assert_true(g_file_get_contents(mine, &kept, NULL, NULL));
    g_assert_cmpstr(kept, ==, "mine\n");
    fake_stop(fake);
}

#define TASK_PAGE \
    "{\"since\": 1, \"kept\": true, \"retention_days\": 180, " \
    "\"tasks\": [{\"id\": \"task-b\", \"state\": \"failed\", " \
    "\"title\": \"Fix it\", \"origin\": \"chief\", \"created_at\": 20}], " \
    "\"next\": \"20:task-b\", \"skipped\": 1, " \
    "\"skipped_tasks\": [\"task-c\"]}"

/*
 * `task list --json`: stdout parses as the array of tasks and holds
 * nothing else; the cursor and what was skipped are one JSON object on
 * the last line of stderr; and every filter goes out in the request.
 */
static void
test_task_list_json_keeps_stdout_clean(void)
{
    FakeDaemon *fake = fake_start(TASK_PAGE);
    g_autofree gchar *out = NULL;
    g_autofree gchar *err = NULL;
    g_autoptr(JsonNode) tasks = NULL;
    g_autoptr(JsonNode) page = NULL;
    g_autoptr(JsonNode) sent = NULL;
    g_autoptr(JsonNode) wanted = NULL;
    g_autoptr(GError) error = NULL;
    JsonObject *object;

    g_assert_cmpint(run_cli_split(
        fake, &out, &err, "task", "list", "--history", "--json", "--origin",
        "chief", "--agent", "scout", "--state", "failed", "--limit", "1",
        "--before", "30:task-a", "--fields", "id, state", NULL), ==, 0);

    tasks = json_from_string(out, &error);
    g_assert_no_error(error);
    g_assert_true(JSON_NODE_HOLDS_ARRAY(tasks));
    g_assert_cmpuint(json_array_get_length(json_node_get_array(tasks)), ==,
                     1);

    /* One line, so `tail -n 1` finds it after any warning. */
    g_strchomp(err);
    g_assert_null(strchr(err, '\n'));
    page = json_from_string(err, &error);
    g_assert_no_error(error);
    object = json_node_get_object(page);
    g_assert_cmpstr(json_object_get_string_member(object, "next"), ==,
                    "20:task-b");
    g_assert_cmpint(json_object_get_int_member(object, "skipped"), ==, 1);
    g_assert_cmpstr(json_array_get_string_element(
        json_object_get_array_member(object, "skipped_tasks"), 0), ==,
        "task-c");

    g_assert_cmpstr(fake->asked, ==, "task.list");
    sent = json_from_string(fake->sent, NULL);
    wanted = json_from_string(
        "{\"history\": true, \"origin\": \"chief\", \"agent\": \"scout\", "
        "\"state\": \"failed\", \"limit\": 1, \"before\": \"30:task-a\", "
        "\"fields\": [\"id\", \"state\"]}", NULL);
    g_assert_true(json_node_equal(sent, wanted));
    fake_stop(fake);
}

/* The end: no tasks is an empty array, and the next page is null. */
static void
test_task_list_json_at_the_end(void)
{
    FakeDaemon *fake = fake_start("{\"tasks\": [], \"skipped\": 0}");
    g_autofree gchar *out = NULL;
    g_autofree gchar *err = NULL;
    g_autoptr(JsonNode) page = NULL;

    g_assert_cmpint(run_cli_split(fake, &out, &err, "task", "list",
                                  "--history", "--json", NULL), ==, 0);
    g_assert_cmpstr(g_strchomp(out), ==, "[]");
    page = json_from_string(err, NULL);
    g_assert_nonnull(page);
    g_assert_true(json_object_get_null_member(json_node_get_object(page),
                                              "next"));
    fake_stop(fake);
}

/*
 * The table: what was skipped and the command for the next page are on
 * stderr, and that command asks the same question again.  A bare time
 * goes out as the number older daemons take.
 */
static void
test_task_list_says_how_to_go_on(void)
{
    FakeDaemon *fake = fake_start(TASK_PAGE);
    g_autofree gchar *out = NULL;
    g_autofree gchar *err = NULL;
    g_autoptr(JsonNode) sent = NULL;

    g_assert_cmpint(run_cli_split(
        fake, &out, &err, "task", "list", "--history", "--state", "failed",
        "--origin", "a b", "--before", "30", NULL), ==, 0);
    g_assert_nonnull(strstr(out, "Fix it"));
    g_assert_null(strstr(out, "Older"));
    g_assert_nonnull(strstr(err, "Skipped 1 that could not be read: task-c"));
    g_assert_nonnull(strstr(err, "Older: clawtilla task list --history "
                            "--state failed --origin 'a b' "
                            "--before 20:task-b\n"));

    sent = json_from_string(fake->sent, NULL);
    g_assert_cmpint(json_object_get_int_member(json_node_get_object(sent),
                                               "before"), ==, 30);
    fake_stop(fake);
}

/* The end of a room, and how to go on; and how far back was asked for. */
static void
test_room_history_says_how_to_go_on(void)
{
    FakeDaemon *fake = fake_start(
        "{\"room\":\"ops\",\"next\":\"m7\",\"messages\":["
        "{\"id\":\"m7\",\"sender\":\"user\",\"body\":\"hello\"}]}");
    g_autofree gchar *out = NULL;
    g_autofree gchar *err = NULL;

    g_assert_cmpint(run_cli_split(fake, &out, &err, "room", "history", "ops",
                                  "--limit", "1", "--before", "m8", NULL),
                    ==, 0);
    g_assert_nonnull(strstr(out, "hello"));
    g_assert_null(strstr(out, "Older"));
    g_assert_nonnull(strstr(err, "Older: clawtilla room history ops "
                                 "--limit 1 --before m7 (or --all)\n"));
    g_assert_nonnull(strstr(fake->sent, "\"before\":\"m8\""));
    g_assert_nonnull(strstr(fake->sent, "\"limit\":\"1\""));
    fake_stop(fake);

    fake = fake_start("{}");
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "room", "history", "ops",
                            "--all", "--limit", "3", NULL), ==, 1);
    g_assert_null(fake->asked);
    fake_stop(fake);
}

/* Refused here, before anything is asked. */
static void
test_task_list_refuses_what_it_cannot_send(void)
{
    static const gchar *const wrong[][2] = {
        { "--limit", "many" }, { "--limit", "0" }, { "--fields", "id" },
        { "--colour", "red" }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(wrong); i++) {
        FakeDaemon *fake = fake_start(TASK_PAGE);
        g_autofree gchar *out = NULL;

        g_assert_cmpint(run_cli(fake, fake->dir, &out, "task", "list",
                                wrong[i][0], wrong[i][1], NULL), ==, 1);
        g_assert_null(fake->asked);
        fake_stop(fake);
    }
}

/* The @member of the first request's payload, as text. */
static gchar *
sent_string(FakeDaemon *fake, const gchar *member)
{
    g_autoptr(JsonNode) sent = NULL;
    gchar *value = NULL;

    g_mutex_lock(&fake->lock);
    if (fake->sent != NULL)
        sent = json_from_string(fake->sent, NULL);
    g_mutex_unlock(&fake->lock);

    g_assert_nonnull(sent);
    value = g_strdup(clawt_ipc_payload_string(json_node_get_object(sent),
                                              member));
    return value;
}

/*
 * A mistyped option is refused, and an id with nothing on disk is not
 * adopted.  `agent import foo --form DIR` made a new agent called foo,
 * started it, and said it had been imported.
 */
static void
test_agent_import_makes_nothing_new(void)
{
    FakeDaemon *fake = fake_start("{\"found\":[{\"id\":\"ghost\"}]}");
    g_autofree gchar *out = NULL;

    g_assert_cmpint(run_cli(fake, fake->dir, &out, "agent", "import", "foo",
                            "--form", "/tmp/x", NULL), ==, 1);
    g_assert_nonnull(strstr(out, "'--form'"));
    fake_stop(fake);

    fake = fake_start("{\"found\":[{\"id\":\"ghost\"}]}");
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "agent", "import", "foo",
                            NULL), ==, 1);
    g_assert_nonnull(strstr(out, "nothing on disk to adopt"));
    g_assert_null(strstr(fake->log->str, "agent.create"));
    fake_stop(fake);

    /* One that is there is adopted, and is not started. */
    fake = fake_start("{\"found\":[{\"id\":\"ghost\"}]}");
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "agent", "import",
                            "ghost", NULL), ==, 0);
    g_assert_nonnull(strstr(fake->log->str,
                            "agent.create {\"id\":\"ghost\","
                            "\"start\":\"false\"}"));
    fake_stop(fake);
}

/* Two secrets in one command are two references, not the last one. */
static void
test_integration_set_sends_every_secret(void)
{
    FakeDaemon *fake = fake_start("{}");
    g_autofree gchar *out = NULL;

    g_assert_cmpint(run_cli(fake, fake->dir, &out, "integration", "set",
                            "home", "access_token=env:TOK",
                            "password=file:/p:q", NULL), ==, 0);
    g_assert_nonnull(strstr(fake->sent,
                            "\"secret_key\":\"access_token\","
                            "\"secret_backend\":\"env\","
                            "\"secret_locator\":\"TOK\""));
    g_assert_nonnull(strstr(fake->sent,
                            "\"secrets\":[{\"key\":\"password\","
                            "\"backend\":\"file\","
                            "\"locator\":\"/p:q\"}]"));
    fake_stop(fake);

    /* A secret's file is one the daemon opens: from here, not from there. */
    {
        g_autofree gchar *here = NULL;
        g_autofree gchar *wanted = NULL;

        fake = fake_start("{}");
        here = realpath(fake->dir, NULL);
        wanted = g_strdup_printf("\"secret_locator\":\"%s/tok\"", here);
        g_clear_pointer(&out, g_free);
        g_assert_cmpint(run_cli(fake, fake->dir, &out, "integration", "set",
                                "home", "password=file:tok", NULL), ==, 0);
        g_assert_nonnull(strstr(fake->sent, wanted));
        fake_stop(fake);
    }
}

/*
 * `connector add` sends each option as the schema has it, and refuses
 * what it cannot send rather than saying the connector was added.
 */
static void
test_connector_add_drops_nothing(void)
{
    static const gchar *const refused[][3] = {
        { "--bogus", "x", "'bogus'" },
        { "--trailing", NULL, "--trailing needs a value" },
        { "stray", NULL, "'stray'" },
        { "--env", "FOO=1", "env is a mapping" },
        { "--name", "other", "'name'" }
    };
    FakeDaemon *fake = fake_start("{}");
    g_autofree gchar *out = NULL;
    gsize i;

    g_assert_cmpint(run_cli(fake, fake->dir, &out, "connector", "add", "my",
                            "--provider", "custom", "--command", "/bin/true",
                            "--args", "-a,b", "--client-secret", "env:S",
                            NULL), ==, 0);
    g_assert_nonnull(strstr(fake->sent, "\"args\":[\"-a\",\"b\"]"));
    g_assert_nonnull(strstr(fake->sent,
                            "\"secret_key\":\"client_secret\","
                            "\"secret_backend\":\"env\""));
    fake_stop(fake);

    for (i = 0; i < G_N_ELEMENTS(refused); i++) {
        g_autofree gchar *said = NULL;

        fake = fake_start("{}");
        g_assert_cmpint(run_cli(fake, fake->dir, &said, "connector", "add",
                                "my", "--provider", "custom", refused[i][0],
                                refused[i][1], NULL), ==, 1);
        g_assert_nonnull(strstr(said, refused[i][2]));
        g_assert_null(fake->asked);
        fake_stop(fake);
    }
}

/*
 * A second download of the same name waits for its own end, not for the
 * first one's, which the daemon still holds; and losing the daemon ends
 * the wait.
 */
static void
test_image_get_waits_for_its_own_download(void)
{
    FakeDaemon *fake = fake_start("{\"name\":\"img\"}");
    g_autofree gchar *out = NULL;

    fake->images = TRUE;
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "image", "vm", "get",
                            "img", NULL), ==, 0);
    g_assert_nonnull(strstr(out, "img is ready: /new/img"));
    g_assert_null(strstr(out, "the old download failed"));
    fake_stop(fake);

    fake = fake_start("{\"name\":\"img\"}");
    fake->images = TRUE;
    fake->hang_up = TRUE;
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "image", "vm", "get",
                            "img", NULL), ==, 1);
    g_assert_nonnull(strstr(out, "lost the daemon"));
    fake_stop(fake);

    /* An end that arrived is the answer, though the daemon went with it. */
    fake = fake_start("{\"name\":\"img\"}");
    fake->images = TRUE;
    fake->hang_up = TRUE;
    fake->ends_first = TRUE;
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "image", "vm", "get",
                            "img", NULL), ==, 0);
    g_assert_nonnull(strstr(out, "img is ready: /new/img"));
    g_assert_null(strstr(out, "lost the daemon"));
    fake_stop(fake);
}

/* -f is an option of `federation log`, not the fleet to follow. */
static void
test_federation_log_f_names_no_fleet(void)
{
    FakeDaemon *fake = fake_start("{\"entries\":[]}");
    g_autofree gchar *out = NULL;
    g_autofree gchar *alias = NULL;

    /* --json ends it after the listing. */
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "federation", "log", "-f",
                            "--json", NULL), ==, 0);
    g_assert_cmpstr(fake->asked, ==, "federation.audit");
    alias = sent_string(fake, "alias");
    g_assert_null(alias);
    fake_stop(fake);

    fake = fake_start("{\"entries\":[]}");
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "federation", "log", "-f",
                            "acme", "--json", NULL), ==, 0);
    alias = sent_string(fake, "alias");
    g_assert_cmpstr(alias, ==, "acme");
    fake_stop(fake);

    /* Following ends, and says so, when the daemon goes. */
    fake = fake_start("{\"entries\":[]}");
    fake->hang_up = TRUE;
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "federation", "log", "-f",
                            NULL), ==, 1);
    g_assert_nonnull(strstr(out, "lost the daemon"));
    fake_stop(fake);
}

/* A reload that refused an agent's configuration is not a success. */
static void
test_config_reload_reports_refusals(void)
{
    FakeDaemon *fake = fake_start(
        "{\"refused\":[{\"agent\":\"scout\",\"message\":\"bad block\"}]}");
    g_autofree gchar *out = NULL;

    g_assert_cmpint(run_cli(fake, fake->dir, &out, "config", "reload", NULL),
                    ==, 1);
    g_assert_nonnull(strstr(out, "scout: bad block"));
    g_assert_null(strstr(out, "Reloaded."));
    fake_stop(fake);

    fake = fake_start("{\"recreate\":[\"scout: its container\"]}");
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "config", "reload", NULL),
                    ==, 0);
    g_assert_nonnull(strstr(out, "Reloaded."));
    g_assert_nonnull(strstr(out, "scout: its container"));
    fake_stop(fake);
}

/*
 * A relative path means the directory the command was typed in; the
 * daemon would look for it from its own.  One that is absolute, or that
 * begins with ~, goes as it was typed.
 */
static void
test_relative_paths_are_the_callers(void)
{
    static const struct {
        const gchar *argv[6];
        const gchar *member;
    } verbs[] = {
        { { "folders", "add", "PATH" }, "source" },
        { { "agent", "mount", "add", "scout", "PATH", "/work" }, "source" },
        { { "skill", "import", "PATH" }, "source" },
        { { "agent", "import", "scout", "--from", "PATH" }, "from" },
        { { "account", "add", "work", "claude-code", "PATH" }, "config_dir" },
        { { "integration", "set", "v", "service_token_file=PATH" },
          "service_token_file" }
    };
    static const gchar *const typed[] = { ".", "./x/../y", "/abs/z", "~/w" };
    gsize i;
    gsize t;

    for (i = 0; i < G_N_ELEMENTS(verbs); i++) {
        for (t = 0; t < G_N_ELEMENTS(typed); t++) {
            FakeDaemon *fake = fake_start("{}");
            g_autofree gchar *here = realpath(fake->dir, NULL);
            g_autofree gchar *wanted = NULL;
            g_autofree gchar *got = NULL;
            g_autofree gchar *out = NULL;
            const gchar *argv[6] = { NULL };
            gsize a;

            g_autofree gchar *setting = NULL;

            for (a = 0; a < G_N_ELEMENTS(argv); a++) {
                argv[a] = g_strcmp0(verbs[i].argv[a], "PATH") == 0
                    ? typed[t] : verbs[i].argv[a];
                if (argv[a] != NULL && g_str_has_suffix(argv[a], "=PATH"))
                    argv[a] = setting = g_strdup_printf(
                        "%.*s%s", (int)strlen(argv[a]) - 4, argv[a],
                        typed[t]);
            }

            wanted = (typed[t][0] == '.')
                ? g_canonicalize_filename(typed[t], here)
                : g_strdup(typed[t]);

            run_cli(fake, fake->dir, &out, argv[0], argv[1], argv[2],
                    argv[3], argv[4], argv[5], NULL);
            got = sent_string(fake, verbs[i].member);
            g_assert_cmpstr(got, ==, wanted);
            fake_stop(fake);
        }
    }
}

/*
 * A project's directory is where the person typing it is, whichever verb
 * takes it: `project set ID directory .` stored the dot, so the project
 * matched no repository.  An empty one still takes the field away.
 */
static void
test_a_project_directory_is_a_full_path(void)
{
    static const struct {
        const gchar *argv[5];
        const gchar *member;
        const gchar *typed;    /* what is joined to here, or NULL for "" */
    } verbs[] = {
        { { "project", "create", "site", "directory=./sub", NULL },
          "directory", "sub" },
        { { "project", "set", "site", "directory", "./sub" }, "value",
          "sub" },
        { { "project", "set", "site", "directory", "." }, "value", "." },
        { { "project", "set", "site", "directory", "" }, "value", NULL }
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(verbs); i++) {
        FakeDaemon *fake = fake_start("{}");
        g_autofree gchar *here = realpath(fake->dir, NULL);
        g_autofree gchar *wanted = verbs[i].typed != NULL
            ? g_canonicalize_filename(verbs[i].typed, here) : g_strdup("");
        g_autofree gchar *got = NULL;
        g_autofree gchar *out = NULL;

        run_cli(fake, fake->dir, &out, verbs[i].argv[0], verbs[i].argv[1],
                verbs[i].argv[2], verbs[i].argv[3], verbs[i].argv[4], NULL);
        got = sent_string(fake, verbs[i].member);
        g_assert_cmpstr(got, ==, wanted);
        fake_stop(fake);
    }
}

/* Words after a free-text argument are part of it, quoted or not. */
static void
test_free_text_is_sent_whole(void)
{
    static const struct {
        const gchar *argv[5];
        const gchar *member;
    } verbs[] = {
        { { "decision", "answer", "d1" }, "answer" },
        { { "task", "comment", "t1" }, "text" },
        { { "task", "review", "t1", "changes" }, "notes" },
        { { "skill", "reject", "p1" }, "note" },
        { { "memory", "search", "scout" }, "query" },
        { { "team", "create", "forge" }, "description" },
        { { "agent", "set", "scout", "description" }, "value" },
        { { "task", "retry", "t1" }, "reason" },
        { { "teach", "start", "scout", "agent" }, "goal" }
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(verbs); i++) {
        FakeDaemon *fake = fake_start("{\"memories\":[],\"total\":0,"
                                      "\"decision\":{\"agent\":\"a\"}}");
        g_autofree gchar *out = NULL;
        g_autofree gchar *got = NULL;
        const gchar *argv[8] = { NULL };
        const gchar *const words[] = { "neither,", "do", "X" };
        gsize n = 0;
        gsize w;

        while (n < G_N_ELEMENTS(verbs[i].argv) && verbs[i].argv[n] != NULL) {
            argv[n] = verbs[i].argv[n];
            n++;
        }
        for (w = 0; w < G_N_ELEMENTS(words); w++)
            argv[n++] = words[w];

        run_cli(fake, fake->dir, &out, argv[0], argv[1], argv[2], argv[3],
                argv[4], argv[5], argv[6], argv[7], NULL);
        got = sent_string(fake, verbs[i].member);
        g_assert_cmpstr(got, ==, "neither, do X");
        fake_stop(fake);
    }
}

/* A setting that is neither yes nor no is refused, not saved as no. */
static void
test_settings_are_read_or_refused(void)
{
    FakeDaemon *fake = fake_start("{}");
    g_autofree gchar *out = NULL;

    g_assert_cmpint(run_cli(fake, fake->dir, &out, "integration", "set",
                            "home", "enabled=on", "encryption=False",
                            "imap_port=993", NULL), ==, 0);
    g_assert_nonnull(strstr(fake->sent, "\"enabled\":true"));
    g_assert_nonnull(strstr(fake->sent, "\"encryption\":false"));
    g_assert_nonnull(strstr(fake->sent, "\"imap_port\":993"));
    fake_stop(fake);

    fake = fake_start("{}");
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "trigger", "set", "hook",
                            "enabled=On", NULL), ==, 0);
    g_assert_nonnull(strstr(fake->sent, "\"enabled\":true"));
    fake_stop(fake);

    fake = fake_start("{}");
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "trigger", "set", "hook",
                            "enabled=ture", NULL), ==, 1);
    g_assert_nonnull(strstr(out, "enabled is true or false, not 'ture'"));
    g_assert_null(fake->asked);
    fake_stop(fake);

    fake = fake_start("{}");
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "integration", "set",
                            "home", "imap_port=abc", NULL), ==, 1);
    g_assert_nonnull(strstr(out, "imap_port is a whole number, not 'abc'"));
    g_assert_null(fake->asked);
    fake_stop(fake);
}

/* An audit line at @seconds, as the daemon publishes it. */
static ClawtEvent *
audit_event(const gchar *kind, gint64 seconds)
{
    ClawtEvent *event = clawt_event_new("federation.audit", "lab");

    clawt_event_set_timestamp(event, seconds * G_USEC_PER_SEC + 5);
    clawt_event_set_detail(event, "direction", "in");
    clawt_event_set_detail(event, "kind", kind);
    clawt_event_set_detail(event, "outcome", "ok");
    return event;
}

static guint
times_in(const gchar *text, const gchar *what)
{
    guint n = 0;

    while ((text = strstr(text, what)) != NULL) {
        text += strlen(what);
        n++;
    }
    return n;
}

/*
 * Following prints what happens from now on, once: not what the daemon
 * still held, which the listing has shown, and stamped with when it
 * happened (VENTURE #1002).
 */
static void
test_following_replays_nothing(void)
{
    static const gchar rows[] =
        "{\"entries\":[{\"time\":1000000,\"direction\":\"in\","
        "\"peer\":\"lab\",\"kind\":\"old.row\",\"outcome\":\"ok\","
        "\"detail\":\"\"}],\"leases\":[]}";
    FakeDaemon *fake = fake_start(rows);
    g_autoptr(GDateTime) then = g_date_time_new_from_unix_local(2000000);
    g_autofree gchar *stamp = g_date_time_format(then, "%F %T  in");
    g_autofree gchar *out = NULL;
    ClawtEvent *view;

    fake->hang_up = TRUE;
    fake->ring = audit_event("old.row", 1000000);
    fake->live = audit_event("new.row", 2000000);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "federation", "log",
                            "--follow", NULL), ==, 1);
    g_assert_cmpuint(times_in(out, "old.row"), ==, 1);
    g_assert_cmpuint(times_in(out, "new.row"), ==, 1);
    /* After the listing, and at its own time. */
    g_assert_nonnull(strstr(strstr(out, "old.row"), "new.row"));
    g_assert_nonnull(strstr(out, stamp));
    fake_stop(fake);

    /* One that is in the listing as well is one line. */
    fake = fake_start(rows);
    fake->hang_up = TRUE;
    fake->live = audit_event("old.row", 1000000);
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "federation", "log", "-f",
                            NULL), ==, 1);
    g_assert_cmpuint(times_in(out, "old.row"), ==, 1);
    fake_stop(fake);

    fake = fake_start(rows);
    fake->hang_up = TRUE;
    view = clawt_event_new("view.offered", "dm:old");
    clawt_event_set_detail(view, "room", "dm:old");
    clawt_event_set_detail(view, "agent", "old-agent");
    fake->ring = view;
    g_clear_pointer(&out, g_free);
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "view", "status",
                            "--watch", NULL), ==, 1);
    g_assert_nonnull(strstr(out, "Remote view is off everywhere."));
    g_assert_null(strstr(out, "old"));
    fake_stop(fake);
}

/* decision list reads its page options, sends them, and names the next. */
static void
test_decision_list_pages(void)
{
    FakeDaemon *fake = fake_start("{\"decisions\":[{\"id\":\"d1\","
                                  "\"agent\":\"a\",\"question\":\"q\","
                                  "\"state\":1,\"urgent\":false,"
                                  "\"settled_by_default\":false}],"
                                  "\"next\":\"99:d1\"}");
    g_autofree gchar *out = NULL;

    g_assert_cmpint(run_cli(fake, fake->dir, &out, "decision", "list",
                            "--limit", "5", "--before", "120:d9", NULL),
                    ==, 0);
    g_assert_nonnull(strstr(fake->sent, "\"open\":\"false\""));
    g_assert_nonnull(strstr(fake->sent, "\"limit\":\"5\""));
    g_assert_nonnull(strstr(fake->sent, "\"before\":\"120:d9\""));
    g_assert_nonnull(strstr(out, "decision list --all --limit 5 "
                                 "--before 99:d1"));
    fake_stop(fake);
}

/* Open questions the answer had no room for are counted, not dropped. */
static void
test_decision_list_says_what_is_left_out(void)
{
    FakeDaemon *fake = fake_start("{\"decisions\":[{\"id\":\"d1\","
                                  "\"agent\":\"a\",\"question\":\"q\","
                                  "\"state\":1,\"urgent\":false,"
                                  "\"settled_by_default\":false}],"
                                  "\"open\":4,\"open_left_out\":3}");
    g_autofree gchar *out = NULL;

    g_assert_cmpint(run_cli(fake, fake->dir, &out, "decision", "list", NULL),
                    ==, 0);
    g_assert_nonnull(strstr(out, "3 more did not fit"));
    fake_stop(fake);
}

/*
 * A link an agent left in its workspace is named and not opened; one the
 * person says is theirs is.  A workspace that is itself a link is no
 * reason: the operator put it there.
 */
static void
test_agent_edit_and_links(void)
{
    static const struct {
        const gchar *file;     /* NULL for all of them */
        const gchar *option;
        gboolean     opened;
    } cases[] = {
        { NULL,       NULL,             FALSE },
        { "SOUL.org", NULL,             FALSE },
        { "USER.org", NULL,             TRUE  },
        { "SOUL.org", "--follow-links", TRUE  },
    };
    g_autofree gchar *dir = g_dir_make_tmp("clawt-edit-XXXXXX", NULL);
    g_autofree gchar *real = g_build_filename(dir, "real", NULL);
    g_autofree gchar *work = g_build_filename(dir, "work", NULL);
    g_autofree gchar *mine = g_build_filename(dir, "bashrc", NULL);
    g_autofree gchar *soul = g_build_filename(work, "SOUL.org", NULL);
    g_autofree gchar *user = g_build_filename(work, "USER.org", NULL);
    g_autofree gchar *files = NULL;
    guint i;

    g_assert_cmpint(g_mkdir(real, 0700), ==, 0);
    g_assert_cmpint(symlink(real, work), ==, 0);
    g_assert_true(g_file_set_contents(mine, "mine", -1, NULL));
    g_assert_true(g_file_set_contents(user, "user", -1, NULL));
    g_assert_cmpint(symlink(mine, soul), ==, 0);
    files = g_strdup_printf(
        "{\"workspace\":\"%s\",\"files\":["
        "{\"name\":\"SOUL.org\",\"path\":\"%s\",\"identity\":true},"
        "{\"name\":\"USER.org\",\"path\":\"%s\",\"identity\":true}]}",
        work, soul, user);

    /* The editor: says what it was given. */
    g_setenv("VISUAL", "echo EDITING", TRUE);
    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        FakeDaemon *fake = fake_start(files);
        g_autofree gchar *out = NULL;
        gint status = run_cli(fake, dir, &out, "agent", "edit", "a",
                              cases[i].file, cases[i].option, NULL);

        g_assert_cmpint(status == 0, ==, cases[i].opened);
        g_assert_cmpint(strstr(out, "EDITING") != NULL, ==, cases[i].opened);
        if (!cases[i].opened)
            g_assert_nonnull(strstr(out, mine));
        fake_stop(fake);
    }
    g_unsetenv("VISUAL");
    clawt_test_remove_tree(dir);
}

/* An option's value is not the fleet's alias, nor one of its settings. */
static void
test_federation_reads_option_values(void)
{
    static const gchar *const options[] = {
        "--task", "--agent", "--limit", NULL
    };
    FakeDaemon *fake;
    g_autofree gchar *out = NULL;
    gsize i;

    for (i = 0; options[i] != NULL; i++) {
        g_autofree gchar *said = NULL;
        g_autofree gchar *alias = NULL;

        fake = fake_start("{\"rooms\":[]}");
        g_assert_cmpint(run_cli(fake, fake->dir, &said, "federation",
                                "transcript", options[i], "7", "lab", NULL),
                        ==, 0);
        alias = sent_string(fake, "alias");
        g_assert_cmpstr(alias, ==, "lab");
        fake_stop(fake);
    }

    fake = fake_start("{}");
    g_assert_cmpint(run_cli(fake, fake->dir, &out, "federation", "set", "lab",
                            "--label", "x=y", "--endpoint", "https://h/?a=b",
                            "cap.exec=deny", NULL), ==, 0);
    g_assert_nonnull(strstr(fake->sent,
                            "\"grant\":{\"cap.exec\":\"deny\"}"));
    g_assert_nonnull(strstr(fake->sent, "\"label\":\"x=y\""));
    fake_stop(fake);
}

/*
 * A word a verb does not read is refused before anything is asked for.
 * `agent rm foo --prge` removed foo, `computer rebuild foo --dry-run`
 * rebuilt it, and `cost --days l0` printed the whole ledger.
 */
static void
test_unread_words_are_refused(void)
{
    static const struct {
        const gchar *argv[7];
        const gchar *said;
    } refused[] = {
        { { "agent", "rm", "foo", "--prge" }, "'--prge'" },
        { { "agent", "reap", "foo", "--froce" }, "'--froce'" },
        { { "agent", "stop", "foo", "--remove" }, "'--remove'" },
        { { "agent", "reset", "foo", "bar" }, "'bar'" },
        { { "agent", "interrupt", "foo", "--now" }, "'--now'" },
        { { "agent", "mount", "add", "foo", "/a", "/b", "--r0" }, "'--r0'" },
        { { "computer", "stop", "foo", "--rmove" }, "'--rmove'" },
        { { "computer", "start", "foo", "bar" }, "'bar'" },
        { { "computer", "restart", "foo", "-r" }, "'-r'" },
        { { "computer", "rebuild", "foo", "--dry-run" }, "'--dry-run'" },
        { { "session", "new", "foo", "--name" }, "'--name'" },
        { { "session", "rename", "foo", "s1", "--name" }, "'--name'" },
        { { "session", "rm", "foo", "--yse" }, "'--yse'" },
        { { "session", "fork", "room", "m1", "--nmae" }, "'--nmae'" },
        { { "folders", "add", "/a", "--r0" }, "'--r0'" },
        { { "memory", "undo", "foo", "3", "--scop", "team" }, "'--scop'" },
        { { "memory", "undo", "foo", "l3" }, "'l3'" },
        { { "memory", "list", "foo", "--categry", "x" }, "'--categry'" },
        { { "federation", "invite", "--teir", "owned" }, "'--teir'" },
        { { "federation", "invite", "--expires", "soon" }, "'soon'" },
        { { "federation", "revoke", "lab", "--tier", "owned" }, "'--tier'" },
        { { "federation", "log", "-F" }, "'-F'" },
        { { "agent", "forget", "foo", "--dry-run" }, "'--dry-run'" },
        { { "agent", "rename", "foo", "bar", "baz" }, "'baz'" },
        { { "team", "rm", "crew", "--dry-run" }, "'--dry-run'" },
        { { "fleet", "export", "--help" }, "'--help'" },
        { { "image", "vm", "rm", "img", "--froce" }, "'--froce'" },
        { { "integration", "rm", "m", "--agent", "foo" }, "'--agent'" },
        { { "task", "checkout-remove", "t", "--froce" }, "'--froce'" },
        { { "resume", "--al" }, "'--al'" },
        { { "grok", "jobs", "--opne" }, "'--opne'" },
        { { "attachment", "get", "a", "--output", "f" }, "'--output'" },
        { { "federation", "log", "--limit", "x" }, "'x'" },
        { { "federation", "log", "--limit" }, "--limit needs a value" },
        { { "office", "character", "foo", "--driect" }, "'--driect'" },
        { { "rehearsal", "rm", "r1", "--jsn" }, "'--jsn'" },
        { { "skill", "test", "s", "--agnt", "a" }, "'--agnt'" },
        { { "trigger", "test", "t", "--rnu" }, "'--rnu'" },
        { { "integration", "matrix-flows", "m", "--agnt" }, "'--agnt'" },
        { { "view", "status", "--wach" }, "'--wach'" },
        { { "browser", "click", "foo", "1o", "20" }, "'1o'" },
        { { "cost", "--days", "foo" }, "'foo'" },
        { { "cost", "--days", "-1" }, "'-1'" }
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(refused); i++) {
        const gchar *const *a = refused[i].argv;
        FakeDaemon *fake = fake_start("{}");
        g_autofree gchar *out = NULL;

        g_assert_cmpint(run_cli(fake, fake->dir, &out, a[0], a[1], a[2],
                                a[3], a[4], a[5], a[6], NULL), ==, 1);
        g_assert_nonnull(strstr(out, refused[i].said));
        g_assert_null(fake->asked);
        fake_stop(fake);
    }
}

/* And the options they do take still arrive. */
static void
test_known_words_are_sent(void)
{
    static const struct {
        const gchar *argv[7];
        const gchar *sent;
    } taken[] = {
        { { "agent", "rm", "foo", "--purge", "--with-computer" },
          "\"remove_files\":\"true\"" },
        { { "agent", "reap", "foo", "--force" }, "\"force\":\"true\"" },
        { { "image", "vm", "rm", "img", "--force" }, "\"force\":true" },
        { { "decision", "delete", "d1" }, "\"d1\"" },
        { { "task", "assign", "t1", "foo" }, "\"agent\":\"foo\"" },
        { { "history", "diff", "3", "4" }, "\"to\":\"4\"" },
        { { "computer", "stop", "foo", "--remove" }, "\"remove\":true" },
        { { "computer", "restart", "foo", "--remove" }, "\"remove\":true" },
        { { "session", "new", "foo", "My", "plan", "--", "two" },
          "\"name\":\"My plan -- two\"" },
        { { "folders", "add", "/a", "/b", "--ro" }, "\"mode\":\"ro\"" },
        { { "memory", "undo", "foo", "3", "--scope", "team" },
          "\"scope\":\"team\",\"id\":3" },
        { { "skill", "test", "s", "t1", "--agent", "a" },
          "\"agent\":\"a\"" }
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(taken); i++) {
        const gchar *const *a = taken[i].argv;
        FakeDaemon *fake = fake_start("{\"runs\":[]}");
        g_autofree gchar *out = NULL;

        g_assert_cmpint(run_cli(fake, fake->dir, &out, a[0], a[1], a[2],
                                a[3], a[4], a[5], a[6], NULL), ==, 0);
        g_assert_nonnull(fake->sent);
        g_assert_nonnull(strstr(fake->sent, taken[i].sent));
        fake_stop(fake);
    }
}

gint
main(gint argc, gchar *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/cli-replies/folders-rm-reports-refusals",
                    test_folders_rm_reports_refusals);
    g_test_add_func("/cli-replies/send-says-it-steered",
                    test_send_says_it_steered);
    g_test_add_func("/cli-replies/attachment-get-replaces-nothing",
                    test_attachment_get_replaces_nothing);
    g_test_add_func("/cli-replies/decision-list-left-out",
                    test_decision_list_says_what_is_left_out);
    g_test_add_func("/cli-replies/agent-edit-and-links",
                    test_agent_edit_and_links);
    g_test_add_func("/cli-replies/decision-list-pages",
                    test_decision_list_pages);
    g_test_add_func("/cli-replies/task-list-json",
                    test_task_list_json_keeps_stdout_clean);
    g_test_add_func("/cli-replies/task-list-json-end",
                    test_task_list_json_at_the_end);
    g_test_add_func("/cli-replies/task-list-next-page",
                    test_task_list_says_how_to_go_on);
    g_test_add_func("/cli-replies/room-history-next-page",
                    test_room_history_says_how_to_go_on);
    g_test_add_func("/cli-replies/task-list-refusals",
                    test_task_list_refuses_what_it_cannot_send);

    g_test_add_func("/cli-replies/agent-import-makes-nothing-new",
                    test_agent_import_makes_nothing_new);
    g_test_add_func("/cli-replies/integration-set-every-secret",
                    test_integration_set_sends_every_secret);
    g_test_add_func("/cli-replies/connector-add-drops-nothing",
                    test_connector_add_drops_nothing);
    g_test_add_func("/cli-replies/image-get-its-own-download",
                    test_image_get_waits_for_its_own_download);
    g_test_add_func("/cli-replies/federation-log-f",
                    test_federation_log_f_names_no_fleet);
    g_test_add_func("/cli-replies/config-reload-refusals",
                    test_config_reload_reports_refusals);
    g_test_add_func("/cli-replies/relative-paths",
                    test_relative_paths_are_the_callers);
    g_test_add_func("/cli-replies/project-directory",
                    test_a_project_directory_is_a_full_path);
    g_test_add_func("/cli-replies/free-text-whole",
                    test_free_text_is_sent_whole);
    g_test_add_func("/cli-replies/settings-read-or-refused",
                    test_settings_are_read_or_refused);
    g_test_add_func("/cli-replies/following-replays-nothing",
                    test_following_replays_nothing);
    g_test_add_func("/cli-replies/federation-option-values",
                    test_federation_reads_option_values);
    g_test_add_func("/cli-replies/unread-words-refused",
                    test_unread_words_are_refused);
    g_test_add_func("/cli-replies/known-words-sent",
                    test_known_words_are_sent);

    return g_test_run();
}
