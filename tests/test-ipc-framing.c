/*
 * test-ipc-framing.c - What the daemon buffers before it has been told who
 *                      is talking to it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The frame size limit was applied to a line that had already been read,
 * and g_data_input_stream_read_line_async() grows its buffer until it
 * finds a newline -- doubling, without bound, whatever
 * g_buffered_input_stream_set_buffer_size() was set to.  So a peer that
 * wrote bytes and no newline made the daemon allocate them all, and the
 * refusal arrived only once it had.
 *
 * `daemon.tailscale` defaults to true, so the daemon binds the machine's
 * tailnet address by default and a peer there is unauthenticated until
 * it says control.hello.  No token was needed to do this: the check runs
 * on a parsed frame, which is behind the allocation.
 *
 * Exercised over a unix socket so `make test` opens no network socket.
 * The reader is the same one either listener uses -- which is the point:
 * the rule belongs to the read, not to the listener somebody noticed.
 */

#include <clawtilla.h>

#include "clawt-test-util.h"

#include <gio/gunixsocketaddress.h>
#include <string.h>
#include <unistd.h>

/*
 * A bound on the iterations rather than on the clock.  A test that can
 * hang is worse than one that fails, and the loop below is waiting for
 * something that either happens quickly or does not happen at all.
 */
#define MAX_TURNS (20000)

static JsonNode *
answer_nothing(JsonNode *request, gpointer user_data)
{
    (void)user_data;

    return clawt_ipc_response_new(request, NULL);
}

/*
 * Iterate until @predicate holds or the budget runs out.
 *
 * Returns: %TRUE if it held
 */
static gboolean
settle(ClawtIpcServer *server, gboolean want_clients)
{
    guint turn;

    for (turn = 0; turn < MAX_TURNS; turn++) {
        gboolean has = clawt_ipc_server_count_clients(server) > 0;

        if (has == want_clients)
            return TRUE;

        g_main_context_iteration(NULL, FALSE);
        g_usleep(200);
    }

    return FALSE;
}

/*
 * A frame with no newline in it is refused at the size it is refused
 * at, not after it has all been buffered.
 *
 * Asserted by the connection being dropped while the peer is still
 * holding it open: the old reader was waiting for a newline that was
 * never coming, growing as it waited, and would have sat there for as
 * long as the peer kept writing.
 */
static void
test_an_endless_frame_is_dropped_before_it_is_buffered(void)
{
    g_autoptr(ClawtIpcServer) server = NULL;
    g_autoptr(GSocketClient) client = NULL;
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *socket_path = NULL;
    g_autofree gchar *chunk = NULL;
    GSocket *socket;
    gsize sent = 0;
    guint turn;

    dir = g_dir_make_tmp("clawt-framing-XXXXXX", &error);
    g_assert_no_error(error);

    socket_path = g_build_filename(dir, "d.sock", NULL);

    server = clawt_ipc_server_new(socket_path);
    clawt_ipc_server_set_handler(server, answer_nothing, NULL, NULL);

    g_assert_true(clawt_ipc_server_start(server, &error));
    g_assert_no_error(error);

    client = g_socket_client_new();
    address = g_unix_socket_address_new(socket_path);
    connection = g_socket_client_connect(client,
                                         G_SOCKET_CONNECTABLE(address),
                                         NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(connection);

    g_assert_true(settle(server, TRUE));

    /*
     * Bytes and no newline, past the largest frame the protocol admits.
     *
     * Written non-blocking, with the loop turned between attempts: a
     * blocking write deadlocks this test outright, because the server's
     * reader runs on the very context the write is stopping us from
     * iterating.  A test that can hang is worse than one that fails.
     */
    socket = g_socket_connection_get_socket(connection);
    g_socket_set_blocking(socket, FALSE);

    chunk = g_malloc(64 * 1024);
    memset(chunk, 'a', 64 * 1024);

    for (turn = 0; turn < MAX_TURNS; turn++) {
        gssize wrote;

        if (clawt_ipc_server_count_clients(server) == 0)
            break;

        if (sent >= (gsize)CLAWT_IPC_MAX_FRAME_BYTES + (1024 * 1024))
            break;

        wrote = g_socket_send(socket, chunk, 64 * 1024, NULL, &error);

        if (wrote > 0)
            sent += (gsize)wrote;
        else if (error != NULL &&
                 !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
            /* The server hung up on us, which is the pass condition. */
            break;

        g_clear_error(&error);
        g_main_context_iteration(NULL, FALSE);
    }

    g_clear_error(&error);

    /* And it is gone, without our ever having sent a newline. */
    g_assert_true(settle(server, FALSE));

    g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
    clawt_ipc_server_stop(server);

    while (g_main_context_iteration(NULL, FALSE))
        ;

    clawt_test_remove_tree(dir);
}

/*
 * And an ordinary frame still works, at a size that spans several reads.
 *
 * The cap has to be a cap on a *frame*, not on a read: a legal frame
 * arrives in as many chunks as it takes and none of them is the whole
 * line.  A fix that refused whenever one read did not contain a newline
 * would pass the test above and break the product.
 *
 * Sized under the socket's own buffer rather than at the megabytes an
 * attachment reaches, because ClawtClient writes synchronously and this
 * server is in the same process on the same context: a write large
 * enough to fill the socket deadlocks the test, not the product, where
 * the two are separate processes.  128 KB is two of
 * CLAWT_IPC_READ_CHUNK_BYTES, which is what this is here to exercise.
 */
static void
test_a_long_but_legal_frame_still_arrives(void)
{
    g_autoptr(ClawtIpcServer) server = NULL;
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *socket_path = NULL;
    g_autofree gchar *big = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();

    dir = g_dir_make_tmp("clawt-framing2-XXXXXX", &error);
    g_assert_no_error(error);

    socket_path = g_build_filename(dir, "d.sock", NULL);

    server = clawt_ipc_server_new(socket_path);
    clawt_ipc_server_set_handler(server, answer_nothing, NULL, NULL);

    g_assert_true(clawt_ipc_server_start(server, &error));
    g_assert_no_error(error);

    client = clawt_client_new(socket_path);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);

    big = g_malloc(128 * 1024 + 1);
    memset(big, 'x', 128 * 1024);
    big[128 * 1024] = '\0';

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "blob");
    json_builder_add_string_value(builder, big);
    json_builder_end_object(builder);

    reply = clawt_client_request(client, "control.ping",
                                 json_builder_get_root(builder), &error);

    g_assert_no_error(error);
    g_assert_nonnull(reply);

    clawt_client_disconnect(client);
    clawt_ipc_server_stop(server);

    while (g_main_context_iteration(NULL, FALSE))
        ;

    clawt_test_remove_tree(dir);
}

/* Past the largest legal frame, and under what the server will queue. */
#define OVERSIZED_REPLY_BYTES (CLAWT_IPC_MAX_FRAME_BYTES + (1024 * 1024))
#define OVERSIZED_REPLY_TIMEOUT_SECONDS (5)

static JsonNode *
answer_task_list_with_an_oversized_reply(JsonNode *request, gpointer user_data)
{
    g_autofree gchar *rows = NULL;

    (void)user_data;

    if (g_strcmp0(clawt_ipc_frame_get_kind(request), "task.list") != 0)
        return clawt_ipc_response_new(request, NULL);

    rows = g_strnfill(OVERSIZED_REPLY_BYTES, 'x');

    return clawt_ipc_response_new(request,
                                  clawt_ipc_payload_new("rows", rows, NULL));
}

/*
 * A reply over the frame limit ends its request when it arrives.
 *
 * Whether the rows are delivered or the request is refused for its size
 * is not this test's business: either tells the caller what happened.
 * Sitting out the timeout with the reply already read does not.
 */
static void
test_an_oversized_reply_does_not_wait_for_the_timeout(void)
{
    g_autoptr(ClawtIpcServer) server = NULL;
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *socket_path = NULL;
    g_autoptr(JsonNode) reply = NULL;
    gboolean request_timed_out;

    dir = g_dir_make_tmp("clawt-framing3-XXXXXX", &error);
    g_assert_no_error(error);

    socket_path = g_build_filename(dir, "d.sock", NULL);

    server = clawt_ipc_server_new(socket_path);
    clawt_ipc_server_set_handler(server,
                                 answer_task_list_with_an_oversized_reply,
                                 NULL, NULL);

    g_assert_true(clawt_ipc_server_start(server, &error));
    g_assert_no_error(error);

    client = clawt_client_new(socket_path);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);

    reply = clawt_client_request_full(client, "task.list", NULL,
                                      OVERSIZED_REPLY_TIMEOUT_SECONDS, &error);

    if (error != NULL)
        g_test_message("the request ended with: %s", error->message);

    request_timed_out = g_error_matches(error, CLAWT_ERROR,
                                        CLAWT_ERROR_TIMEOUT);
    g_assert_false(request_timed_out);

    if (reply != NULL) {
        const gchar *rows = clawt_ipc_payload_string(
            json_node_get_object(reply), "rows");

        g_assert_no_error(error);
        g_assert_nonnull(rows);
        g_assert_cmpuint(strlen(rows), ==, OVERSIZED_REPLY_BYTES);
    } else {
        /* Any wording about the size, but not just a lost connection. */
        g_assert_nonnull(error);
        g_assert_true(g_regex_match_simple(
            "size|limit|large|big|long|exceed|byte|MiB|MB",
            error->message, G_REGEX_CASELESS, 0));
    }

    clawt_client_disconnect(client);
    clawt_ipc_server_stop(server);

    while (g_main_context_iteration(NULL, FALSE))
        ;

    clawt_test_remove_tree(dir);
}

/* ── A daemon that says what a test tells it to ──────────────────── */

/*
 * What the scripted daemon answers with once it has read @requests
 * requests after the hello.  "@1" and "@2" in @reply are the first and
 * second request's ids, and "@pad" is OVERSIZED_REPLY_BYTES of text.
 */
typedef struct {
    guint        requests;
    const gchar *reply;
} Script;

/* Runs on the service's own thread, until the client hangs up. */
static gboolean
run_script(GThreadedSocketService *service, GSocketConnection *connection,
           GObject *source, gpointer user_data)
{
    const Script *script = user_data;
    g_autoptr(GDataInputStream) in = g_data_input_stream_new(
        g_io_stream_get_input_stream(G_IO_STREAM(connection)));
    GOutputStream *out = g_io_stream_get_output_stream(
        G_IO_STREAM(connection));
    g_autoptr(GString) reply = g_string_new(script->reply);
    g_autofree gchar *pad = g_strnfill(OVERSIZED_REPLY_BYTES, 'x');
    guint seen;

    (void)service;
    (void)source;

    for (seen = 0; ; seen++) {
        g_autofree gchar *line = g_data_input_stream_read_line(in, NULL, NULL,
                                                               NULL);
        g_autoptr(JsonNode) request = line != NULL
            ? clawt_ipc_frame_from_line(line, NULL) : NULL;
        g_autoptr(JsonNode) answer = NULL;
        g_autofree gchar *text = NULL;

        if (request == NULL)
            return TRUE;

        if (seen >= 1 && seen <= script->requests) {
            g_autofree gchar *slot = g_strdup_printf("@%u", seen);

            g_string_replace(reply, slot, clawt_ipc_frame_get_id(request), 0);

            if (seen == script->requests) {
                g_string_replace(reply, "@pad", pad, 0);
                g_output_stream_write_all(out, reply->str, reply->len, NULL,
                                          NULL, NULL);
            }
            continue;
        }

        /* The hello, and whatever is asked after the script has run. */
        answer = clawt_ipc_response_new(request, NULL);
        text = clawt_ipc_frame_to_line(answer);
        g_output_stream_write_all(out, text, strlen(text), NULL, NULL, NULL);
    }
}

typedef struct {
    gchar          *dir;
    GSocketService *service;
    ClawtClient    *client;
} Scripted;

static void
scripted_start(Scripted *self, const Script *script)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GSocketAddress) address = NULL;
    g_autofree gchar *path = NULL;

    /* Nothing here may hang: every wait below ends in seconds or never. */
    alarm(60);

    self->dir = g_dir_make_tmp("clawt-scripted-XXXXXX", &error);
    g_assert_no_error(error);
    path = g_build_filename(self->dir, "d.sock", NULL);

    /*
     * More threads than connections: at its limit the service stops
     * accepting and starts again from the thread that ends, which is
     * after this test has closed the listener.
     */
    self->service = g_threaded_socket_service_new(8);
    address = g_unix_socket_address_new(path);
    g_assert_true(g_socket_listener_add_address(
        G_SOCKET_LISTENER(self->service), address, G_SOCKET_TYPE_STREAM,
        G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL, &error));
    g_assert_no_error(error);
    g_signal_connect(self->service, "run", G_CALLBACK(run_script),
                     (gpointer)script);
    g_socket_service_start(self->service);

    self->client = clawt_client_new(path);
    g_assert_true(clawt_client_connect(self->client, &error));
    g_assert_no_error(error);
}

static void
scripted_stop(Scripted *self)
{
    clawt_client_disconnect(self->client);
    g_object_unref(self->client);
    g_socket_service_stop(self->service);
    g_socket_listener_close(G_SOCKET_LISTENER(self->service));

    while (g_main_context_iteration(NULL, FALSE))
        ;

    g_object_unref(self->service);
    clawt_test_remove_tree(self->dir);
    g_free(self->dir);
    alarm(0);
}

typedef struct {
    gboolean  done;
    JsonNode *reply;
    GError   *error;
} Answer;

static void
on_answer(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Answer *answer = user_data;

    answer->reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
                                                &answer->error);
    answer->done = TRUE;
}

static void
answer_clear(Answer *answer)
{
    g_clear_pointer(&answer->reply, json_node_unref);
    g_clear_error(&answer->error);
}

static void
count_resync(ClawtClient *client, gpointer user_data)
{
    (void)client;
    (*(guint *)user_data)++;
}

/* A failure is then CLAWT_ERROR_TIMEOUT rather than a test that hangs. */
#define SCRIPTED_TIMEOUT_SECONDS (10)

/* Asks two things at once and waits for both. */
static void
ask_two(Scripted *self, Answer *first, Answer *second)
{
    clawt_client_request_async_full(self->client, "task.list", NULL,
                                    SCRIPTED_TIMEOUT_SECONDS, NULL,
                                    on_answer, first);
    clawt_client_request_async_full(self->client, "agent.list", NULL,
                                    SCRIPTED_TIMEOUT_SECONDS, NULL,
                                    on_answer, second);

    while (!first->done || !second->done)
        g_main_context_iteration(NULL, TRUE);
}

/* The connection survived whatever the script sent. */
static void
assert_still_answers(Scripted *self)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = clawt_client_request(self->client,
                                                     "control.status", NULL,
                                                     &error);

    g_assert_no_error(error);
    g_assert_nonnull(reply);
}

/*
 * A daemon that sends an over-long reply anyway -- an older one -- ends
 * the request it answers, by the id at the front of it, and no other.
 */
static void
test_an_oversized_reply_ends_its_own_request(void)
{
    static const Script script = {
        2,
        "{\"v\":1,\"kind\":\"task.list\",\"id\":\"@1\",\"ok\":true,"
        "\"payload\":{\"rows\":\"@pad\"}}\n"
        "{\"v\":1,\"kind\":\"agent.list\",\"id\":\"@2\",\"ok\":true}\n"
    };
    Scripted self = { 0 };
    Answer first = { 0 };
    Answer second = { 0 };

    scripted_start(&self, &script);
    ask_two(&self, &first, &second);

    g_assert_error(first.error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
    g_assert_nonnull(strstr(first.error->message, "task.list"));
    g_assert_nonnull(strstr(first.error->message, "8388608 byte"));
    g_assert_no_error(second.error);
    g_assert_nonnull(second.reply);

    assert_still_answers(&self);
    answer_clear(&first);
    answer_clear(&second);
    scripted_stop(&self);
}

/*
 * One whose id cannot be read before the payload could be either's
 * answer, so both end rather than either wait out its timeout.  It never
 * gets a newline either: the client must not need one to give up.
 */
static void
test_an_oversized_reply_with_no_id_ends_every_request(void)
{
    static const Script script = {
        2, "{\"v\":1,\"ok\":true,\"payload\":{\"id\":\"@1\",\"rows\":\"@pad"
    };
    Scripted self = { 0 };
    Answer first = { 0 };
    Answer second = { 0 };

    scripted_start(&self, &script);
    ask_two(&self, &first, &second);

    g_assert_error(first.error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
    g_assert_error(second.error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);

    answer_clear(&first);
    answer_clear(&second);
    scripted_stop(&self);
}

/* A reply that is not JSON was dropped the same way, at any size. */
static void
test_an_unparseable_reply_ends_its_own_request(void)
{
    static const Script script = {
        2,
        "{\"v\":1,\"kind\":\"task.list\",\"id\":\"@1\",\"ok\":tru\n"
        "{\"v\":1,\"kind\":\"agent.list\",\"id\":\"@2\",\"ok\":true}\n"
    };
    Scripted self = { 0 };
    Answer first = { 0 };
    Answer second = { 0 };

    scripted_start(&self, &script);
    ask_two(&self, &first, &second);

    g_assert_error(first.error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
    g_assert_no_error(second.error);

    answer_clear(&first);
    answer_clear(&second);
    scripted_stop(&self);
}

/*
 * An over-long event answers nobody: the requests outstanding are left
 * alone, and the client is told its view has a hole.
 */
static void
test_an_oversized_event_fails_no_request(void)
{
    static const Script script = {
        2,
        "{\"v\":1,\"kind\":\"event\",\"payload\":{\"kind\":\"message\","
        "\"detail\":{\"body\":\"@pad\"}}}\n"
        "{\"v\":1,\"kind\":\"task.list\",\"id\":\"@1\",\"ok\":true}\n"
        "{\"v\":1,\"kind\":\"agent.list\",\"id\":\"@2\",\"ok\":true}\n"
    };
    Scripted self = { 0 };
    Answer first = { 0 };
    Answer second = { 0 };
    GLogLevelFlags fatal;
    guint resyncs = 0;

    scripted_start(&self, &script);
    g_signal_connect(self.client, "resync", G_CALLBACK(count_resync),
                     &resyncs);

    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
    ask_two(&self, &first, &second);
    g_log_set_always_fatal(fatal);

    g_assert_no_error(first.error);
    g_assert_no_error(second.error);
    g_assert_cmpuint(resyncs, ==, 1);

    answer_clear(&first);
    answer_clear(&second);
    scripted_stop(&self);
}

/*
 * A request the daemon would refuse is refused before it is sent: the
 * daemon's refusal names no request and closes the connection, which
 * took everything else outstanding with it.
 */
static void
test_an_oversized_request_is_not_sent(void)
{
    static const Script script = { 0, "" };
    g_autofree gchar *body = g_strnfill(OVERSIZED_REPLY_BYTES, 'x');
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;
    Scripted self = { 0 };

    scripted_start(&self, &script);

    reply = clawt_client_request(self.client, "room.send",
                                 clawt_ipc_payload_new("body", body, NULL),
                                 &error);
    g_assert_null(reply);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    g_assert_nonnull(strstr(error->message, "room.send"));

    assert_still_answers(&self);
    scripted_stop(&self);
}

/* The id of the connection that asked, for a push to it. */
static JsonNode *
answer_and_note_client(JsonNode *request, gpointer user_data)
{
    gpointer *slots = user_data;

    *(guint64 *)slots[1] = clawt_ipc_server_get_current_client(slots[0]);

    return clawt_ipc_response_new(request, NULL);
}

/*
 * The daemon's own end.  An over-long reply becomes an error to that
 * request with the limit and what to do in it; an over-long push is not
 * sent and says so; and the connection goes on after both.
 */
static void
test_the_server_sends_nothing_its_client_would_refuse(void)
{
    g_autoptr(ClawtIpcServer) server = NULL;
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(JsonNode) push = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *text = g_strnfill(OVERSIZED_REPLY_BYTES, 'x');
    GLogLevelFlags fatal;
    guint64 connection = 0;
    gpointer slots[2];

    alarm(60);
    dir = g_dir_make_tmp("clawt-framing4-XXXXXX", &error);
    g_assert_no_error(error);
    path = g_build_filename(dir, "d.sock", NULL);

    server = clawt_ipc_server_new(path);
    clawt_ipc_server_set_handler(server,
                                 answer_task_list_with_an_oversized_reply,
                                 NULL, NULL);
    g_assert_true(clawt_ipc_server_start(server, &error));
    client = clawt_client_new(path);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);

    reply = clawt_client_request(client, "task.list", NULL, &error);
    g_assert_null(reply);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
    g_assert_nonnull(strstr(error->message, "the reply to task.list is"));
    g_assert_nonnull(strstr(error->message, "8388608 byte"));
    g_assert_nonnull(strstr(error->message, "--limit"));
    g_assert_nonnull(strstr(error->message, "--fields"));
    g_clear_error(&error);

    slots[0] = server;
    slots[1] = &connection;
    clawt_ipc_server_set_handler(server, answer_and_note_client, slots, NULL);
    reply = clawt_client_request(client, "agent.list", NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(connection, >, 0);

    push = clawt_ipc_request_new("view.call", NULL);
    clawt_ipc_frame_set_payload(push, clawt_ipc_payload_new("text", text,
                                                            NULL));
    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
    g_assert_false(clawt_ipc_server_push_to(server, connection, push));
    g_log_set_always_fatal(fatal);
    g_assert_true(clawt_ipc_server_client_is_open(server, connection));

    clawt_client_disconnect(client);
    clawt_ipc_server_stop(server);

    while (g_main_context_iteration(NULL, FALSE))
        ;

    clawt_test_remove_tree(dir);
    alarm(0);
}

/*
 * A payload built from string pairs carries its numbers as strings, and
 * the bundled clients build every payload that way.  "limit": "5000" was
 * read as no limit given, so an export of a long conversation held the
 * daemon's default fifty messages and called itself whole.
 */
static void
test_a_number_in_a_string_is_a_number(void)
{
    g_autoptr(JsonNode) node = clawt_ipc_payload_new("limit", "5000",
                                                     "back", "-3",
                                                     "word", "many",
                                                     "part", "50 or so",
                                                     "none", "",
                                                     NULL);
    JsonObject *payload = json_node_get_object(node);

    json_object_set_int_member(payload, "whole", 7);
    json_object_set_double_member(payload, "half", 1.5);

    g_assert_cmpint(clawt_ipc_payload_int(payload, "limit", 50), ==, 5000);
    g_assert_cmpint(clawt_ipc_payload_int(payload, "back", 50), ==, -3);
    g_assert_cmpint(clawt_ipc_payload_int(payload, "whole", 50), ==, 7);

    /* what is not a whole number is still not one */
    g_assert_cmpint(clawt_ipc_payload_int(payload, "word", 50), ==, 50);
    g_assert_cmpint(clawt_ipc_payload_int(payload, "part", 50), ==, 50);
    g_assert_cmpint(clawt_ipc_payload_int(payload, "none", 50), ==, 50);
    g_assert_cmpint(clawt_ipc_payload_int(payload, "half", 50), ==, 50);
    g_assert_cmpint(clawt_ipc_payload_int(payload, "missing", 50), ==, 50);
    g_assert_cmpint(clawt_ipc_payload_int(NULL, "limit", 50), ==, 50);
}

/*
 * clawt_ipc_payload_new() writes strings, so a number a client sends with it
 * is one.  Read as absent, a history limit of 5000 was the default fifty.
 */
static void
test_a_number_sent_as_text_is_a_number(void)
{
    g_autoptr(JsonNode) node = clawt_ipc_payload_new(
        "limit", "5000", "below", "-3", "units", "50x", "empty", "",
        "big", "99999999999999999999", NULL);
    JsonObject *payload = json_node_get_object(node);

    g_assert_cmpint(clawt_ipc_payload_int(payload, "limit", 50), ==, 5000);
    g_assert_cmpint(clawt_ipc_payload_int(payload, "below", 50), ==, -3);
    g_assert_cmpint(clawt_ipc_payload_int(payload, "units", 7), ==, 7);
    g_assert_cmpint(clawt_ipc_payload_int(payload, "empty", 7), ==, 7);
    g_assert_cmpint(clawt_ipc_payload_int(payload, "big", 7), ==, 7);
    g_assert_cmpint(clawt_ipc_payload_int(payload, "absent", 7), ==, 7);
}

/*
 * An editor sends what was changed in it.  What it merely holds is what
 * the thing was when it was opened, and sending that puts back every
 * change made elsewhere since.
 */
static void
test_changes_are_all_that_is_sent(void)
{
    g_autoptr(JsonNode) before = json_from_string(
        "{\"id\":\"a\",\"text\":\"one\",\"on\":true,\"n\":3,"
        "\"list\":[\"x\",\"\"],\"until\":\"friday\"}", NULL);
    g_autoptr(JsonNode) same = json_node_copy(before);
    g_autoptr(JsonNode) now = json_from_string(
        "{\"id\":\"a\",\"text\":\"two\",\"on\":true,\"n\":3,"
        "\"list\":[\"x\"],\"new\":\"\"}", NULL);
    g_autoptr(JsonNode) sent = NULL;
    g_autoptr(JsonNode) kept = NULL;
    g_autoptr(JsonNode) whole = NULL;
    g_autoptr(JsonNode) wanted = NULL;
    g_autofree gchar *without = NULL;

    g_assert_null(clawt_ipc_payload_changes(same, before, "id", TRUE));

    sent = clawt_ipc_payload_changes(now, before, "id", TRUE);
    wanted = json_from_string(
        "{\"id\":\"a\",\"text\":\"two\",\"list\":[\"x\"],\"new\":\"\","
        "\"until\":null}", NULL);
    g_assert_true(json_node_equal(sent, wanted));

    /* a field that is not shown for this choice is left alone */
    kept = clawt_ipc_payload_changes(now, before, "id", FALSE);
    without = json_to_string(kept, FALSE);
    g_assert_null(strstr(without, "until"));

    /* a number, a switch, a list and a condition are emptied like a text */
    {
        g_autoptr(JsonNode) held = json_from_string(
            "{\"id\":\"a\",\"limit\":3,\"rate\":1.5,\"on\":true,"
            "\"list\":[\"x\"],\"when\":{\"var\":\"y\"}}", NULL);
        g_autoptr(JsonNode) bare = json_from_string("{\"id\":\"a\"}", NULL);
        g_autoptr(JsonNode) all = json_from_string(
            "{\"id\":\"a\",\"limit\":null,\"rate\":null,\"on\":null,"
            "\"list\":null,\"when\":null}", NULL);
        g_autoptr(JsonNode) cleared =
            clawt_ipc_payload_changes(bare, held, "id", TRUE);

        g_assert_nonnull(cleared);
        g_assert_true(json_node_equal(cleared, all));
        g_assert_null(clawt_ipc_payload_changes(bare, held, "id", FALSE));
    }

    /* a new thing has nothing before it: all of it goes */
    whole = clawt_ipc_payload_changes(now, NULL, "id", TRUE);
    g_assert_true(json_node_equal(whole, now));
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/ipc-framing/endless-frame-is-dropped",
                    test_an_endless_frame_is_dropped_before_it_is_buffered);
    g_test_add_func("/ipc-framing/long-legal-frame-arrives",
                    test_a_long_but_legal_frame_still_arrives);
    g_test_add_func("/ipc-framing/oversized-reply-does-not-wait",
                    test_an_oversized_reply_does_not_wait_for_the_timeout);
    g_test_add_func("/ipc-framing/oversized-reply-ends-its-request",
                    test_an_oversized_reply_ends_its_own_request);
    g_test_add_func("/ipc-framing/oversized-reply-without-id",
                    test_an_oversized_reply_with_no_id_ends_every_request);
    g_test_add_func("/ipc-framing/unparseable-reply",
                    test_an_unparseable_reply_ends_its_own_request);
    g_test_add_func("/ipc-framing/oversized-event",
                    test_an_oversized_event_fails_no_request);
    g_test_add_func("/ipc-framing/oversized-request-not-sent",
                    test_an_oversized_request_is_not_sent);
    g_test_add_func("/ipc-framing/server-never-sends-over-the-limit",
                    test_the_server_sends_nothing_its_client_would_refuse);

    g_test_add_func("/ipc-framing/only-changes-are-sent",
                    test_changes_are_all_that_is_sent);
    g_test_add_func("/ipc-framing/number-in-a-string",
                    test_a_number_in_a_string_is_a_number);
    g_test_add_func("/ipc-framing/number-sent-as-text",
                    test_a_number_sent_as_text_is_a_number);

    return g_test_run();
}
