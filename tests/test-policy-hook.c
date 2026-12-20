/*
 * test-policy-hook.c - The Claude Code policy hook refuses before it is killed
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Claude Code kills a PreToolUse hook at the `timeout` in its settings and
 * counts that as a failure, and a failed hook lets the tool run -- Bash
 * and Write included -- unless the settings mark it to block.  So the hook
 * must refuse on its own first: by --deadline, which the daemon writes
 * below that timeout from the same ask timeout.
 *
 * Each test runs the real `clawtilla policy-hook` against a fake daemon on
 * a unix socket that says hello and then misbehaves: never answers the
 * question, never answers the hello, or hangs up while the hook waits.
 * The hook must exit 2 -- the code Claude Code reads as "blocked" -- with
 * a reason on stderr, and do it before the moment Claude Code would have
 * killed it for that deadline.  That moment is also when the test gives
 * up on the hook and kills it, which is what Claude Code would do and is
 * a failure here.  Two small checks that the fake is a fair daemon --
 * a yes runs, a no refuses with its reason -- keep "exits 2" from being
 * true for some reason that has nothing to do with the deadline.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

/* What the hook is given: small, so a test takes seconds. */
#define HOOK_TEST_DEADLINE_SECONDS (2)

/* ── A daemon that says hello and then does not do its job ────────── */

typedef enum {
    FAKE_SILENT_ON_CHECK,   /* answers the hello, never the question */
    FAKE_SILENT_ON_HELLO,   /* never answers the hello */
    FAKE_DROP_ON_CHECK,     /* answers the hello, hangs up on the question */
    FAKE_ALLOW,             /* a fair daemon: yes */
    FAKE_DENY               /* a fair daemon: no, with a reason */
} FakeMode;

typedef struct {
    FakeMode  mode;
    gchar    *dir;
    gchar    *path;
    GSocket  *listener;
    GThread  *thread;
    GMutex    lock;
    GCond     cond;
    gboolean  saw_hello;
    gboolean  saw_check;
    gchar    *check_tool;
    gboolean  stop;
} FakeDaemon;

/* Writes one frame as a line; a peer that has gone is not an error here. */
static void
fake_send(GOutputStream *out, JsonNode *frame)
{
    g_autofree gchar *line = clawt_ipc_frame_to_line(frame);

    g_output_stream_write_all(out, line, strlen(line), NULL, NULL, NULL);
}

/* One of the fake's flags, read under its lock. */
static gboolean
fake_flag(FakeDaemon *fake, const gboolean *flag)
{
    gboolean value;

    g_mutex_lock(&fake->lock);
    value = *flag;
    g_mutex_unlock(&fake->lock);

    return value;
}

/* Blocks the fake's thread until the test is done with it. */
static void
fake_hold(FakeDaemon *fake)
{
    g_mutex_lock(&fake->lock);
    while (!fake->stop)
        g_cond_wait(&fake->cond, &fake->lock);
    g_mutex_unlock(&fake->lock);
}

/*
 * Accepts by polling, so a hook that never connects -- one that refused
 * at once, say -- leaves a thread the test can still stop and join.
 */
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
            return client;
        }
    }
}

static gpointer
fake_daemon_thread(gpointer data)
{
    FakeDaemon *fake = data;
    g_autoptr(GSocket) socket = fake_accept(fake);
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GDataInputStream) in = NULL;
    GOutputStream *out;
    g_autofree gchar *hello_line = NULL;
    g_autofree gchar *check_line = NULL;
    g_autoptr(JsonNode) hello = NULL;
    g_autoptr(JsonNode) check = NULL;

    if (socket == NULL)
        return NULL;

    connection = g_socket_connection_factory_create_connection(socket);
    in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(connection)));
    out = g_io_stream_get_output_stream(G_IO_STREAM(connection));

    /* The hello. */
    hello_line = g_data_input_stream_read_line(in, NULL, NULL, NULL);
    hello = hello_line != NULL ? clawt_ipc_frame_from_line(hello_line, NULL) : NULL;
    if (hello == NULL)
        return NULL;

    g_mutex_lock(&fake->lock);
    fake->saw_hello = TRUE;
    g_mutex_unlock(&fake->lock);

    if (fake->mode == FAKE_SILENT_ON_HELLO) {
        fake_hold(fake);
        return NULL;
    }

    {
        g_autoptr(JsonNode) reply = clawt_ipc_response_new(
            hello, clawt_ipc_payload_new(NULL, NULL));

        fake_send(out, reply);
    }

    /* The question. */
    check_line = g_data_input_stream_read_line(in, NULL, NULL, NULL);
    check = check_line != NULL ? clawt_ipc_frame_from_line(check_line, NULL) : NULL;
    if (check == NULL || g_strcmp0(clawt_ipc_frame_get_kind(check), "policy.check") != 0)
        return NULL;

    g_mutex_lock(&fake->lock);
    fake->saw_check = TRUE;
    fake->check_tool = g_strdup(clawt_ipc_payload_string(
        clawt_ipc_frame_get_payload(check), "tool"));
    g_mutex_unlock(&fake->lock);

    switch (fake->mode) {
    case FAKE_SILENT_ON_CHECK:
        fake_hold(fake);
        break;

    case FAKE_DROP_ON_CHECK:
        g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
        break;

    case FAKE_ALLOW:
    case FAKE_DENY: {
        g_autoptr(JsonNode) payload = json_node_new(JSON_NODE_OBJECT);
        g_autoptr(JsonObject) object = json_object_new();
        g_autoptr(JsonNode) reply = NULL;

        json_object_set_boolean_member(object, "allowed", fake->mode == FAKE_ALLOW);
        json_object_set_string_member(object, "reason", "Refused by the fake's rule.");
        json_node_set_object(payload, object);
        reply = clawt_ipc_response_new(check, g_steal_pointer(&payload));
        fake_send(out, reply);
        fake_hold(fake);
        break;
    }

    case FAKE_SILENT_ON_HELLO:
    default:
        break;
    }

    return NULL;
}

static FakeDaemon *
fake_daemon_start(FakeMode mode)
{
    FakeDaemon *fake = g_new0(FakeDaemon, 1);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSocketAddress) address = NULL;

    fake->mode = mode;
    fake->dir = g_dir_make_tmp("clawt-hook-XXXXXX", &error);
    g_assert_no_error(error);
    fake->path = g_build_filename(fake->dir, "daemon.sock", NULL);
    g_mutex_init(&fake->lock);
    g_cond_init(&fake->cond);

    fake->listener = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
                                  G_SOCKET_PROTOCOL_DEFAULT, &error);
    g_assert_no_error(error);
    address = g_unix_socket_address_new(fake->path);
    g_assert_true(g_socket_bind(fake->listener, address, TRUE, &error));
    g_assert_true(g_socket_listen(fake->listener, &error));
    g_assert_no_error(error);
    g_socket_set_blocking(fake->listener, FALSE);

    fake->thread = g_thread_new("fake-daemon", fake_daemon_thread, fake);

    return fake;
}

static void
fake_daemon_stop(FakeDaemon *fake)
{
    g_mutex_lock(&fake->lock);
    fake->stop = TRUE;
    g_cond_broadcast(&fake->cond);
    g_mutex_unlock(&fake->lock);

    g_thread_join(fake->thread);
    g_socket_close(fake->listener, NULL);
    g_object_unref(fake->listener);
    g_mutex_clear(&fake->lock);
    g_cond_clear(&fake->cond);
    clawt_test_remove_tree(fake->dir);
    g_free(fake->check_tool);
    g_free(fake->path);
    g_free(fake->dir);
    g_free(fake);
}

/* ── Running the hook the way Claude Code does ────────────────────── */

typedef struct {
    gboolean  done;
    gboolean  killed;
    gchar    *err;
} HookRun;

static void
on_communicated(GObject *source, GAsyncResult *result, gpointer user_data)
{
    HookRun *run = user_data;

    g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result,
                                         NULL, &run->err, NULL);
    run->done = TRUE;
}

/* Claude Code's kill, at the timeout it would have been given. */
static gboolean
on_claude_timeout(gpointer user_data)
{
    GSubprocess *process = user_data;

    g_object_set_data(G_OBJECT(process), "killed", GINT_TO_POINTER(TRUE));
    g_subprocess_force_exit(process);

    return G_SOURCE_REMOVE;
}

typedef struct {
    gint     status;        /* exit status, or -1 when it did not exit */
    gboolean killed;        /* still running at Claude Code's timeout */
    gint64   elapsed_ms;
    gchar   *err;
} HookResult;

static void
hook_result_clear(HookResult *result)
{
    g_clear_pointer(&result->err, g_free);
}

/*
 * One tool call through `clawtilla policy-hook`, killed -- as Claude Code
 * would kill it -- if it is still running at the timeout the daemon
 * writes for @deadline_seconds (the same distance above the deadline as
 * clawt_policy_hook_timeout_seconds() is above
 * clawt_policy_hook_deadline_seconds()).
 */
static void
run_hook_input(FakeDaemon *fake, const gchar *input, gint deadline_seconds,
               gboolean offline_reads, HookResult *result)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(GSubprocess) process = NULL;
    g_autoptr(GSource) kill_source = NULL;
    g_autofree gchar *token_file = g_build_filename(fake->dir, "token", NULL);
    g_autofree gchar *deadline_arg = g_strdup_printf("%d", deadline_seconds);
    gint kill_after = clawt_policy_hook_timeout_seconds(1) -
                      clawt_policy_hook_deadline_seconds(1) + deadline_seconds;
    const gchar *argv[] = {
        BUILD_OUTDIR "/clawtilla", "policy-hook",
        "--agent", "ruled",
        "--token-file", token_file,
        "--socket", fake->path,
        "--deadline", deadline_arg,
        offline_reads ? "--offline-reads" : NULL,
        NULL
    };
    HookRun run = { FALSE, FALSE, NULL };
    gint64 started;

    g_assert_true(g_file_set_contents(token_file, "tok\n", -1, &error));

    g_main_context_push_thread_default(context);

    started = g_get_monotonic_time();
    process = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDIN_PIPE |
                                      G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                      G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
    g_assert_no_error(error);

    g_subprocess_communicate_utf8_async(process, input, NULL, on_communicated, &run);

    kill_source = g_timeout_source_new_seconds((guint)kill_after);
    g_source_set_callback(kill_source, on_claude_timeout, process, NULL);
    g_source_attach(kill_source, context);

    while (!run.done)
        g_main_context_iteration(context, TRUE);

    g_source_destroy(kill_source);
    g_main_context_pop_thread_default(context);

    result->elapsed_ms = (g_get_monotonic_time() - started) / 1000;
    result->killed = g_object_get_data(G_OBJECT(process), "killed") != NULL;
    result->status = g_subprocess_get_if_exited(process)
        ? g_subprocess_get_exit_status(process) : -1;
    result->err = g_steal_pointer(&run.err);
}

static void
run_hook(FakeDaemon *fake, const gchar *tool, gint deadline_seconds,
         gboolean offline_reads, HookResult *result)
{
    g_autofree gchar *input = g_strdup_printf(
        "{\"tool_name\":\"%s\",\"tool_input\":{\"command\":\"true\","
        "\"file_path\":\"/tmp/x\",\"content\":\"y\"}}", tool);

    run_hook_input(fake, input, deadline_seconds, offline_reads, result);
}

/*
 * The deadline was what ended it: the hook got as far as the wait,
 * waited, and refused with a reason before Claude Code would have killed
 * it.
 */
static void
assert_refused_at_deadline(const HookResult *result, gint deadline_seconds)
{
    g_test_message("exit %d after %" G_GINT64_FORMAT " ms; stderr: %s",
                   result->status, result->elapsed_ms,
                   result->err != NULL ? result->err : "(none)");

    g_assert_false(result->killed);
    g_assert_cmpint(result->status, ==, 2);
    g_assert_nonnull(result->err);
    g_assert_nonnull(strstr(result->err, "Blocked"));
    g_assert_nonnull(strstr(result->err, "within"));

    /* It waited for the answer rather than failing for some other reason. */
    g_assert_cmpint(result->elapsed_ms, >=, (deadline_seconds - 1) * 1000);
}

/* ── The tests ────────────────────────────────────────────────────── */

static void
check_silent_after_hello(const gchar *tool, gboolean offline_reads)
{
    FakeDaemon *fake = fake_daemon_start(FAKE_SILENT_ON_CHECK);
    HookResult result = { 0 };

    run_hook(fake, tool, HOOK_TEST_DEADLINE_SECONDS, offline_reads, &result);
    assert_refused_at_deadline(&result, HOOK_TEST_DEADLINE_SECONDS);

    /* The question was asked: this is the daemon not answering it. */
    g_assert_true(fake_flag(fake, &fake->saw_check));
    g_mutex_lock(&fake->lock);
    g_assert_cmpstr(fake->check_tool, ==, tool);
    g_mutex_unlock(&fake->lock);

    hook_result_clear(&result);
    fake_daemon_stop(fake);
}

static void
test_silent_daemon_bash(void)
{
    check_silent_after_hello("Bash", FALSE);
}

static void
test_silent_daemon_write(void)
{
    check_silent_after_hello("Write", FALSE);
}

/*
 * --offline-reads lets a read run when the daemon cannot be reached.  A
 * daemon that was reached, asked, and did not answer is not that, so the
 * read is refused like anything else.
 */
static void
test_silent_daemon_read_offline(void)
{
    check_silent_after_hello("Read", TRUE);
}

/* A hello that never comes back is waited on under the same deadline. */
static void
test_silent_hello(void)
{
    FakeDaemon *fake = fake_daemon_start(FAKE_SILENT_ON_HELLO);
    HookResult result = { 0 };

    run_hook(fake, "Bash", HOOK_TEST_DEADLINE_SECONDS, FALSE, &result);
    assert_refused_at_deadline(&result, HOOK_TEST_DEADLINE_SECONDS);
    g_assert_true(fake_flag(fake, &fake->saw_hello));
    g_assert_false(fake_flag(fake, &fake->saw_check));

    hook_result_clear(&result);
    fake_daemon_stop(fake);
}

/* A daemon that hangs up mid-wait is a refusal, at once. */
static void
check_dropped(const gchar *tool)
{
    FakeDaemon *fake = fake_daemon_start(FAKE_DROP_ON_CHECK);
    HookResult result = { 0 };

    run_hook(fake, tool, HOOK_TEST_DEADLINE_SECONDS * 10, FALSE, &result);
    g_test_message("exit %d after %" G_GINT64_FORMAT " ms; stderr: %s",
                   result.status, result.elapsed_ms,
                   result.err != NULL ? result.err : "(none)");

    g_assert_false(result.killed);
    g_assert_cmpint(result.status, ==, 2);
    g_assert_true(fake_flag(fake, &fake->saw_check));
    g_mutex_lock(&fake->lock);
    g_assert_cmpstr(fake->check_tool, ==, tool);
    g_mutex_unlock(&fake->lock);
    g_assert_nonnull(result.err);
    g_assert_nonnull(strstr(result.err, "Blocked"));
    g_assert_nonnull(strstr(result.err, "closed the connection"));

    hook_result_clear(&result);
    fake_daemon_stop(fake);
}

static void
test_dropped_bash(void)
{
    check_dropped("Bash");
}

static void
test_dropped_write(void)
{
    check_dropped("Write");
}

/* The fake is a fair daemon: a yes runs the call, a no refuses it. */
static void
test_fake_answers(void)
{
    FakeDaemon *allow = fake_daemon_start(FAKE_ALLOW);
    FakeDaemon *deny = NULL;
    HookResult result = { 0 };

    run_hook(allow, "Bash", HOOK_TEST_DEADLINE_SECONDS * 10, FALSE, &result);
    g_assert_false(result.killed);
    g_assert_cmpint(result.status, ==, 0);
    hook_result_clear(&result);
    fake_daemon_stop(allow);

    deny = fake_daemon_start(FAKE_DENY);
    run_hook(deny, "Bash", HOOK_TEST_DEADLINE_SECONDS * 10, FALSE, &result);
    g_assert_false(result.killed);
    g_assert_cmpint(result.status, ==, 2);
    g_assert_nonnull(strstr(result.err, "Refused by the fake's rule."));
    hook_result_clear(&result);
    fake_daemon_stop(deny);
}

/*
 * The summary of a call is cut to 400 bytes.  Cut mid-character, the
 * question was not UTF-8, the daemon could not read it, and a Write of
 * Japanese text was blocked at the deadline as if nobody had answered
 * (VENTURE #875).  The tool_input here is {"content":"..."} so byte 400
 * falls inside a three-byte character: the fair daemon must be able to
 * read the question and say yes.
 */
static void
test_cut_on_a_character(void)
{
    FakeDaemon *fake = fake_daemon_start(FAKE_ALLOW);
    GString *input = g_string_new("{\"tool_name\":\"Write\","
                                  "\"tool_input\":{\"content\":\"");
    HookResult result = { 0 };
    guint i;

    for (i = 0; i < 200; i++)
        g_string_append(input, "\xe3\x81\x82");
    g_string_append(input, "\"}}");

    run_hook_input(fake, input->str, HOOK_TEST_DEADLINE_SECONDS * 10, FALSE,
                   &result);
    g_test_message("exit %d after %" G_GINT64_FORMAT " ms; stderr: %s",
                   result.status, result.elapsed_ms,
                   result.err != NULL ? result.err : "(none)");
    g_assert_false(result.killed);
    g_assert_true(fake_flag(fake, &fake->saw_check));
    g_assert_cmpint(result.status, ==, 0);

    hook_result_clear(&result);
    g_string_free(input, TRUE);
    fake_daemon_stop(fake);
}

gint
main(gint argc, gchar *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/policy-hook/deadline/silent-daemon-bash", test_silent_daemon_bash);
    g_test_add_func("/policy-hook/deadline/silent-daemon-write", test_silent_daemon_write);
    g_test_add_func("/policy-hook/deadline/silent-daemon-read-offline",
                    test_silent_daemon_read_offline);
    g_test_add_func("/policy-hook/deadline/silent-hello", test_silent_hello);
    g_test_add_func("/policy-hook/dropped/bash", test_dropped_bash);
    g_test_add_func("/policy-hook/dropped/write", test_dropped_write);
    g_test_add_func("/policy-hook/fake-answers", test_fake_answers);
    g_test_add_func("/policy-hook/cut-on-a-character", test_cut_on_a_character);

    return g_test_run();
}
