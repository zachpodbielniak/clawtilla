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
 * included.  Each runs the real `clawtilla` against a fake daemon on a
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
    for (n = 0; n < 4; n++) {
        g_autofree gchar *line = g_data_input_stream_read_line(in, NULL, NULL,
                                                               NULL);
        g_autoptr(JsonNode) frame = NULL;
        g_autoptr(JsonNode) reply = NULL;
        const gchar *kind;

        if (line == NULL)
            break;
        frame = clawt_ipc_frame_from_line(line, NULL);
        if (frame == NULL)
            break;
        kind = clawt_ipc_frame_get_kind(frame);

        if (n == 0) {
            reply = clawt_ipc_response_new(frame,
                                           clawt_ipc_payload_new(NULL, NULL));
        } else {
            g_mutex_lock(&fake->lock);
            if (fake->asked == NULL)
                fake->asked = g_strdup(kind);
            g_mutex_unlock(&fake->lock);
            reply = clawt_ipc_response_new(frame,
                                           json_from_string(fake->payload,
                                                            NULL));
        }
        fake_send(out, reply);
    }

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
    g_free(fake->payload);
    g_free(fake->path);
    g_free(fake->dir);
    g_free(fake);
}

/*
 * Runs `clawtilla -s <fake> ARGS...` in @cwd, under timeout(1) at 20 s.
 * Returns the exit status; *@out holds stdout and stderr together.
 */
static gint
run_cli(FakeDaemon *fake, const gchar *cwd, gchar **out,
        const gchar *first, ...)
{
    g_autoptr(GPtrArray) argv = g_ptr_array_new();
    g_autoptr(GSubprocessLauncher) launcher = NULL;
    g_autoptr(GSubprocess) process = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *cli = g_canonicalize_filename(BUILD_OUTDIR "/clawtilla",
                                                    NULL);
    gchar *stdout_text = NULL;
    const gchar *arg;
    va_list args;

    /* A CLI that hangs is a failure, never a hung suite. */
    g_ptr_array_add(argv, (gpointer)"timeout");
    g_ptr_array_add(argv, (gpointer)"20");
    /* Absolute: it runs in @cwd, where the build directory is not. */
    g_ptr_array_add(argv, cli);
    g_ptr_array_add(argv, (gpointer)"-s");
    g_ptr_array_add(argv, fake->path);
    va_start(args, first);
    for (arg = first; arg != NULL; arg = va_arg(args, const gchar *))
        g_ptr_array_add(argv, (gpointer)arg);
    va_end(args);
    g_ptr_array_add(argv, NULL);

    launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                         G_SUBPROCESS_FLAGS_STDERR_MERGE);
    g_subprocess_launcher_set_cwd(launcher, cwd);
    process = g_subprocess_launcher_spawnv(
        launcher, (const gchar * const *)argv->pdata, &error);
    g_assert_no_error(error);

    g_assert_true(g_subprocess_communicate_utf8(process, NULL, NULL,
                                                &stdout_text, NULL, &error));

    *out = stdout_text != NULL ? stdout_text : g_strdup("");
    g_test_message("clawtilla said: %s", *out);
    return g_subprocess_get_if_exited(process)
        ? g_subprocess_get_exit_status(process) : -1;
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

    return g_test_run();
}
