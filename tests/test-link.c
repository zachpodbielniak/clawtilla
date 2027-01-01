/*
 * test-link.c - The daemon end of an agent connection
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The most valuable test here is the last one: it runs a real
 * LcClawtillaChannel against a real ClawtLinkServer over a real socket.
 * Both sides were written from the same protocol description, which is
 * exactly the situation where two plausible readings diverge and neither
 * side's own tests notice.
 */

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>

#include "clawt-test-util.h"

typedef struct {
    gchar           *dir;
    gchar           *socket_path;
    ClawtLinkServer *server;
} Fixture;

static void
fixture_setup(Fixture *fixture)
{
    fixture->dir = g_dir_make_tmp("clawt-link-XXXXXX", NULL);
    fixture->socket_path = g_build_filename(fixture->dir, "agents.sock", NULL);
    fixture->server = clawt_link_server_new(fixture->socket_path);
}

static void
fixture_teardown(Fixture *fixture)
{
    if (fixture->server != NULL) {
        clawt_link_server_stop(fixture->server);
        g_clear_object(&fixture->server);
    }

    g_unlink(fixture->socket_path);
    clawt_test_remove_tree(fixture->dir);

    g_clear_pointer(&fixture->socket_path, g_free);
    g_clear_pointer(&fixture->dir, g_free);
}

static gboolean
pump_until(gboolean (*predicate)(gpointer), gpointer data, guint max_ms)
{
    guint waited = 0;

    while (!predicate(data) && waited < max_ms) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
        waited++;
    }

    return predicate(data);
}

/* ── A hand-driven client, so the tests can send exactly what they mean ── */

typedef struct {
    GSocketConnection *connection;
    GDataInputStream  *input;
    GOutputStream     *output;
} Client;

static gboolean
client_connect(Client *client, const gchar *path)
{
    g_autoptr(GSocketClient) socket_client = g_socket_client_new();
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
    g_autoptr(GError) error = NULL;

    client->connection = g_socket_client_connect(
        socket_client, G_SOCKET_CONNECTABLE(address), NULL, &error);

    if (client->connection == NULL)
        return FALSE;

    client->input = g_data_input_stream_new(
        g_io_stream_get_input_stream(G_IO_STREAM(client->connection)));
    g_data_input_stream_set_newline_type(client->input,
                                         G_DATA_STREAM_NEWLINE_TYPE_LF);
    client->output =
        g_io_stream_get_output_stream(G_IO_STREAM(client->connection));

    return TRUE;
}

static void
client_close(Client *client)
{
    g_clear_object(&client->input);
    client->output = NULL;

    if (client->connection != NULL) {
        g_io_stream_close(G_IO_STREAM(client->connection), NULL, NULL);
        g_clear_object(&client->connection);
    }
}

static void
client_send(Client *client, const gchar *json)
{
    g_autoptr(GError) error = NULL;

    g_output_stream_write_all(client->output, json, strlen(json), NULL, NULL,
                              &error);
    g_output_stream_write_all(client->output, "\n", 1, NULL, NULL, &error);
    g_assert_no_error(error);
}

typedef struct {
    gchar    *line;
    gsize     length;
    gboolean  done;
} ReadResult;

static void
on_client_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ReadResult *read = user_data;
    g_autoptr(GError) error = NULL;

    read->line = g_data_input_stream_read_line_finish(
        G_DATA_INPUT_STREAM(source), result, &read->length, &error);
    read->done = TRUE;
}

static gboolean
read_is_done(gpointer data)
{
    return ((ReadResult *)data)->done;
}

/*
 * Reads one frame, pumping the main loop while it waits.
 *
 * Asynchronous rather than blocking, for two reasons.  The server lives in
 * this same process and needs main-loop iterations to notice a request and
 * answer it, so a blocking read waits for a reply that can never be
 * written.  And checking "is the socket readable" first is not enough: the
 * bytes waiting may be half a line, and the blocking refill then stalls
 * anyway -- which is exactly how this deadlocked the first time.
 *
 * Returns NULL on timeout, so a broken link fails as a test rather than
 * hanging the suite.
 */
static JsonObject *
client_read(Client *client, gchar **out_kind)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(GError) error = NULL;
    ReadResult read = { NULL, 0, FALSE };
    JsonObject *envelope;

    g_data_input_stream_read_line_async(client->input, G_PRIORITY_DEFAULT,
                                        NULL, on_client_line, &read);

    if (!pump_until(read_is_done, &read, 3000))
        return NULL;

    if (read.line == NULL)
        return NULL;

    if (!json_parser_load_from_data(parser, read.line, (gssize)read.length,
                                    &error)) {
        g_free(read.line);
        return NULL;
    }

    g_free(read.line);

    envelope = json_node_get_object(json_parser_get_root(parser));
    if (envelope == NULL)
        return NULL;

    if (out_kind != NULL)
        *out_kind = g_strdup(json_object_get_string_member(envelope, "kind"));

    return json_object_ref(envelope);
}


/*
 * How many rivals the contest test sends.  Comfortably past the
 * threshold, so the test does not encode the exact number the server
 * picked -- it asserts the behaviour on either side of it instead.
 */
#define CONTEST_ROUNDS 6

typedef struct {
    gchar *agent_id;
    guint  count;
} Contest;

/*
 * The contest is announced with g_warning, and g_test_init() makes
 * warnings fatal.  The test wants that line -- asserting the level is
 * half the point, since the defect is that this ran for forty-five
 * minutes with nothing above g_info -- so it catches the warning instead
 * of dying on it, and puts the fatal mask back afterwards.
 */
static gboolean saw_contest_warning = FALSE;

static void
capture_contest_warning(const gchar *domain, GLogLevelFlags level,
                        const gchar *message, gpointer user_data)
{
    if (strstr(message, "has had its link taken") != NULL)
        saw_contest_warning = TRUE;
    else
        g_test_fail_printf("unexpected warning: %s", message);
}

/*
 * The contest window is a minute.  A test cannot wait for it and must
 * not sleep for it, so it supplies the seconds itself.
 */
static gint64 fake_seconds = 1000;

static gint64
fake_clock(gpointer user_data)
{
    (void)user_data;

    return fake_seconds;
}

static void
on_link_contested(ClawtLinkServer *server, const gchar *agent_id,
                  gpointer user_data)
{
    Contest *contest = user_data;

    g_free(contest->agent_id);
    contest->agent_id = g_strdup(agent_id);
    contest->count++;
}

/* ── Tests ───────────────────────────────────────────────────────── */

static void
test_server_starts_and_restricts_the_socket(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    GStatBuf st;

    fixture_setup(&fixture);

    g_assert_true(clawt_link_server_start(fixture.server, &error));
    g_assert_no_error(error);
    g_assert_true(g_file_test(fixture.socket_path, G_FILE_TEST_EXISTS));

    /* Everything an agent may do goes through here, so nobody else gets in. */
    g_assert_cmpint(g_stat(fixture.socket_path, &st), ==, 0);
    g_assert_cmpint(st.st_mode & 0077, ==, 0);

    fixture_teardown(&fixture);
}

/*
 * A socket left by a daemon that crashed must not stop the next one, but a
 * socket a LIVE daemon is using must: unlinking that would leave its agents
 * talking to a path that no longer exists.
 */
static void
test_stale_socket_is_cleared_but_live_one_is_not(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtLinkServer) second = NULL;

    fixture_setup(&fixture);

    /* A file where the socket goes, with nothing listening: stale. */
    g_assert_true(g_file_set_contents(fixture.socket_path, "", -1, &error));
    g_assert_true(clawt_link_server_start(fixture.server, &error));
    g_assert_no_error(error);

    /* Now a second server on the same path must refuse. */
    second = clawt_link_server_new(fixture.socket_path);
    g_assert_false(clawt_link_server_start(second, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS);

    fixture_teardown(&fixture);
}

typedef struct {
    Fixture *fixture;
    gchar   *added;
    gchar   *removed;
    gchar   *last_body;
    gchar   *last_sender;
    gchar   *typing_agent;
    gboolean typing;
    gboolean typing_seen;
} Capture;

static void
on_link_added(ClawtLinkServer *server, const gchar *agent_id, gpointer data)
{
    Capture *capture = data;

    g_free(capture->added);
    capture->added = g_strdup(agent_id);
}

static void
on_link_removed(ClawtLinkServer *server, const gchar *agent_id, gpointer data)
{
    Capture *capture = data;

    g_free(capture->removed);
    capture->removed = g_strdup(agent_id);
}

static void
on_server_message(ClawtLinkServer *server, const gchar *agent_id,
                  const gchar *room_id, const gchar *body,
                  const gchar *thread_id, gpointer data)
{
    Capture *capture = data;

    g_free(capture->last_body);
    g_free(capture->last_sender);
    capture->last_body = g_strdup(body);
    capture->last_sender = g_strdup(agent_id);
}

static void
on_server_typing(ClawtLinkServer *server, const gchar *agent_id,
                 const gchar *room_id, gboolean typing, gpointer data)
{
    Capture *capture = data;

    g_free(capture->typing_agent);
    capture->typing_agent = g_strdup(agent_id);
    capture->typing = typing;
    capture->typing_seen = TRUE;
}

static gboolean
have_added(gpointer data) { return ((Capture *)data)->added != NULL; }

static gboolean
have_typing(gpointer data) { return ((Capture *)data)->typing_seen; }

static gboolean
have_removed(gpointer data) { return ((Capture *)data)->removed != NULL; }

static gboolean
have_body(gpointer data) { return ((Capture *)data)->last_body != NULL; }

static void
capture_clear(Capture *capture)
{
    g_clear_pointer(&capture->added, g_free);
    g_clear_pointer(&capture->removed, g_free);
    g_clear_pointer(&capture->last_body, g_free);
    g_clear_pointer(&capture->last_sender, g_free);
    g_clear_pointer(&capture->typing_agent, g_free);
    capture->typing = FALSE;
    capture->typing_seen = FALSE;
}

static void
test_handshake_registers_the_agent(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    g_autofree gchar *kind = NULL;

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":"
        "{\"agent_id\":\"chief\",\"agent_name\":\"Chief\"}}");

    g_assert_true(pump_until(have_added, &capture, 2000));
    g_assert_cmpstr(capture.added, ==, "chief");

    welcome = client_read(&client, &kind);
    g_assert_nonnull(welcome);
    g_assert_cmpstr(kind, ==, "control.welcome");

    g_assert_nonnull(clawt_link_server_get_link(fixture.server, "chief"));
    g_assert_cmpuint(clawt_link_server_count_links(fixture.server), ==, 1);

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

static gboolean
auth_only_chief(const gchar *agent_id, const gchar *token, gpointer data)
{
    (void)data;
    return g_strcmp0(agent_id, "chief") == 0 &&
           g_strcmp0(token, "correct-token") == 0;
}

/*
 * The socket's permissions keep other users out; the token keeps agents on
 * this machine from claiming each other's identity and reading each other's
 * mail.
 */
static void
test_bad_token_is_refused(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) response = NULL;
    g_autofree gchar *kind = NULL;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    clawt_link_server_set_auth_func(fixture.server, auth_only_chief, NULL, NULL);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":"
        "{\"agent_id\":\"chief\",\"token\":\"wrong\"}}");

    response = client_read(&client, &kind);
    g_assert_nonnull(response);
    g_assert_cmpstr(kind, ==, "control.error");

    g_assert_null(capture.added);
    g_assert_cmpuint(clawt_link_server_count_links(fixture.server), ==, 0);

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/*
 * VENTURE #229: a chat.message_out carrying `failed` (libreclaw 0.32.1)
 * says why while ::message is emitted, and only then; an ordinary one
 * says nothing.
 */
typedef struct {
    ClawtLinkServer *server;
    gchar           *failure;
    gchar           *body;
    gboolean         seen;
} FailureCapture;

static void
on_failure_message(ClawtLinkServer *server, const gchar *agent_id,
                   const gchar *room_id, const gchar *body,
                   const gchar *thread_id, gpointer data)
{
    FailureCapture *capture = data;
    ClawtLink *link = clawt_link_server_get_link(server, agent_id);

    g_free(capture->failure);
    g_free(capture->body);
    capture->failure = g_strdup(link != NULL
                                ? clawt_link_get_reply_failure(link) : NULL);
    capture->body = g_strdup(body);
    capture->seen = TRUE;
}

static gboolean
have_failure_message(gpointer data)
{
    return ((FailureCapture *)data)->seen;
}

static void
test_a_failed_reply_says_why(void)
{
    Fixture fixture = { 0 };
    FailureCapture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    ClawtLink *link;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "message",
                     G_CALLBACK(on_failure_message), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    welcome = client_read(&client, NULL);

    client_send(&client,
        "{\"v\":1,\"kind\":\"chat.message_out\",\"payload\":"
        "{\"room_id\":\"task:1\",\"body\":\"Invalid API key\","
        "\"failed\":true,\"failure\":\"Invalid API key\"}}");
    g_assert_true(pump_until(have_failure_message, &capture, 2000));
    g_assert_cmpstr(capture.failure, ==, "Invalid API key");

    /* Outside the emission it is gone. */
    link = clawt_link_server_get_link(fixture.server, "chief");
    g_assert_null(clawt_link_get_reply_failure(link));

    capture.seen = FALSE;
    client_send(&client,
        "{\"v\":1,\"kind\":\"chat.message_out\",\"payload\":"
        "{\"room_id\":\"task:1\",\"body\":\"all done\"}}");
    g_assert_true(pump_until(have_failure_message, &capture, 2000));
    g_assert_null(capture.failure);
    g_assert_cmpstr(capture.body, ==, "all done");

    g_free(capture.failure);
    g_free(capture.body);
    client_close(&client);
    fixture_teardown(&fixture);
}

/* Chat before identifying has nowhere to be routed and nobody to be from. */
static void
test_message_before_hello_is_refused(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) response = NULL;
    g_autofree gchar *kind = NULL;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "message",
                     G_CALLBACK(on_server_message), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"chat.message_out\",\"payload\":"
        "{\"body\":\"who am I?\"}}");

    response = client_read(&client, &kind);
    g_assert_cmpstr(kind, ==, "control.error");
    g_assert_null(capture.last_body);

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/*
 * A reconnect replaces the previous link.  Keeping both would send messages
 * to whichever the table happened to hold, with the stale one never
 * noticing it had been superseded.
 */
static void
test_reconnect_replaces_the_previous_link(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client first = { 0 };
    Client second = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome_one = NULL;
    g_autoptr(JsonObject) welcome_two = NULL;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&first, fixture.socket_path));
    client_send(&first,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome_one = client_read(&first, NULL);

    g_clear_pointer(&capture.added, g_free);

    g_assert_true(client_connect(&second, fixture.socket_path));
    client_send(&second,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome_two = client_read(&second, NULL);

    /* Still exactly one link for that agent, and it is the new one. */
    g_assert_cmpuint(clawt_link_server_count_links(fixture.server), ==, 1);
    g_assert_true(clawt_link_is_open(
        clawt_link_server_get_link(fixture.server, "chief")));

    client_close(&first);
    client_close(&second);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/*
 * Two live processes serving one agent id, which is what a restart that
 * did not stop the old child leaves behind.
 *
 * Each one's hello took the link from the other, so delivery for that
 * agent became a coin flip between them and the daemon reported it
 * healthy throughout -- it has a link, it is running.  Observed on this
 * fleet flapping every five seconds for forty-five minutes with nothing
 * above g_info to say so.
 *
 * The contest has to be recognised from the pattern rather than from the
 * peer, because the honest reconnect below is indistinguishable at a
 * single hello: same id, same token, live incumbent.  What separates
 * them is that a reconnect happens once and a contest does not stop.
 */
static void
test_a_contested_id_is_fenced_rather_than_flapped(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Contest contest = { 0 };
    Client incumbent = { 0 };
    Client rival[CONTEST_ROUNDS] = { { 0 } };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    guint round;
    ClawtLink *held;
    GLogLevelFlags previous_fatal;
    guint warning_handler;

    saw_contest_warning = FALSE;
    previous_fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    warning_handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_WARNING,
                                        capture_contest_warning, NULL);

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_signal_connect(fixture.server, "link-contested",
                     G_CALLBACK(on_link_contested), &contest);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&incumbent, fixture.socket_path));
    client_send(&incumbent,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&incumbent, NULL);
    g_assert_nonnull(welcome);

    /* Nothing contested yet: one connection, no evictions. */
    g_assert_cmpuint(clawt_link_server_count_evictions(fixture.server,
                                                       "chief"), ==, 0);
    g_assert_false(clawt_link_server_is_contested(fixture.server, "chief"));

    /*
     * Rivals arrive one after another, exactly as the second libreclaw
     * did.  Each is a fresh connection claiming an id that already has a
     * live link.
     */
    for (round = 0; round < CONTEST_ROUNDS; round++) {
        g_autofree gchar *kind = NULL;
        g_autoptr(JsonObject) answer = NULL;

        g_assert_true(client_connect(&rival[round], fixture.socket_path));
        client_send(&rival[round],
            "{\"v\":1,\"kind\":\"control.hello\","
            "\"payload\":{\"agent_id\":\"chief\"}}");

        answer = client_read(&rival[round], &kind);
        g_assert_nonnull(answer);

        if (clawt_link_server_is_contested(fixture.server, "chief")) {
            /*
             * Fenced: the rival is told no, rather than being handed an
             * agent that somebody else is already serving.
             */
            g_assert_cmpstr(kind, ==, "control.error");
        } else {
            g_assert_cmpstr(kind, ==, "control.welcome");
        }
    }

    /*
     * The contest was noticed, said so once, and said it at a level an
     * operator sees.  The last part is the whole point of the defect:
     * this ran for forty-five minutes with nothing above g_info.
     */
    g_assert_true(saw_contest_warning);
    g_assert_true(clawt_link_server_is_contested(fixture.server, "chief"));
    g_assert_cmpstr(contest.agent_id, ==, "chief");
    g_assert_cmpuint(contest.count, ==, 1);

    /*
     * And the flapping stopped: exactly one link is held for that agent,
     * it is open, and the last rival did not get it.
     */
    g_assert_cmpuint(clawt_link_server_count_links(fixture.server), ==, 1);
    held = clawt_link_server_get_link(fixture.server, "chief");
    g_assert_nonnull(held);
    g_assert_true(clawt_link_is_open(held));

    client_close(&incumbent);
    for (round = 0; round < CONTEST_ROUNDS; round++)
        client_close(&rival[round]);

    g_free(contest.agent_id);
    capture_clear(&capture);
    fixture_teardown(&fixture);

    g_log_remove_handler("Clawtilla", warning_handler);
    g_log_set_always_fatal(previous_fatal);
}

/*
 * The control, and the reason the fence counts rather than refuses on
 * sight: one agent genuinely reconnecting must still be able to.
 *
 * Refusing every connection that finds a live incumbent would strand an
 * agent whose previous socket has not finished closing -- the failure
 * on_link_closed() is already written to avoid.  So a single replacement
 * has to stay ordinary, uncontested and unfenced.
 */
static void
test_an_ordinary_reconnect_is_not_contested(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Contest contest = { 0 };
    Client first = { 0 };
    Client second = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome_one = NULL;
    g_autoptr(JsonObject) welcome_two = NULL;
    g_autofree gchar *kind = NULL;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_signal_connect(fixture.server, "link-contested",
                     G_CALLBACK(on_link_contested), &contest);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&first, fixture.socket_path));
    client_send(&first,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome_one = client_read(&first, NULL);
    g_clear_pointer(&capture.added, g_free);

    g_assert_true(client_connect(&second, fixture.socket_path));
    client_send(&second,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome_two = client_read(&second, &kind);

    /* It was welcomed, not refused, and it holds the link. */
    g_assert_cmpstr(kind, ==, "control.welcome");
    g_assert_cmpuint(clawt_link_server_count_links(fixture.server), ==, 1);
    g_assert_true(clawt_link_is_open(
        clawt_link_server_get_link(fixture.server, "chief")));

    /* One displacement is recorded, and one is not a contest. */
    g_assert_cmpuint(clawt_link_server_count_evictions(fixture.server,
                                                       "chief"), ==, 1);
    g_assert_false(clawt_link_server_is_contested(fixture.server, "chief"));
    g_assert_null(contest.agent_id);
    g_assert_cmpuint(contest.count, ==, 0);

    client_close(&first);
    client_close(&second);
    g_free(contest.agent_id);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/*
 * A contest ends by nothing happening, and the fence has to end with it.
 *
 * The losing process goes away and simply stops connecting: no further
 * hello arrives, so nothing runs to lower a count that only fell when
 * one did.  clawt_link_server_is_contested() answered from the raw
 * record and therefore said TRUE for ever -- an agent healthy for hours
 * still reading as contested to anything that asked, which is a report
 * of a second process that is not there and sends whoever reads it
 * looking for one.
 *
 * Both halves are asserted, because they can fail apart.  The getter
 * going quiet is not the same as the fence lifting: a build where the
 * window is applied only when reading would report the agent healthy
 * and go on refusing its connections, which is the worse of the two and
 * the one an operator could not diagnose.  So the last rival must be
 * welcomed, not merely uncounted.
 */
static void
test_a_contest_that_has_ended_is_no_longer_reported(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Contest contest = { 0 };
    Client incumbent = { 0 };
    Client rival[CONTEST_ROUNDS] = { { 0 } };
    Client returning = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    g_autoptr(JsonObject) answer = NULL;
    g_autofree gchar *kind = NULL;
    guint round;
    GLogLevelFlags previous_fatal;
    guint warning_handler;

    saw_contest_warning = FALSE;
    fake_seconds = 1000;
    previous_fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    warning_handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_WARNING,
                                        capture_contest_warning, NULL);

    fixture_setup(&fixture);
    clawt_link_server_set_clock(fixture.server, fake_clock, NULL, NULL);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_signal_connect(fixture.server, "link-contested",
                     G_CALLBACK(on_link_contested), &contest);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&incumbent, fixture.socket_path));
    client_send(&incumbent,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&incumbent, NULL);
    g_assert_nonnull(welcome);

    /* Fought over, at one instant as far as the clock is concerned. */
    for (round = 0; round < CONTEST_ROUNDS; round++) {
        g_autoptr(JsonObject) ignored = NULL;

        g_assert_true(client_connect(&rival[round], fixture.socket_path));
        client_send(&rival[round],
            "{\"v\":1,\"kind\":\"control.hello\","
            "\"payload\":{\"agent_id\":\"chief\"}}");
        ignored = client_read(&rival[round], NULL);
        g_assert_nonnull(ignored);
    }

    g_assert_true(saw_contest_warning);
    g_assert_true(clawt_link_server_is_contested(fixture.server, "chief"));
    g_assert_cmpuint(clawt_link_server_count_evictions(fixture.server,
                                                       "chief"), >, 0);

    /* The rival gives up and nothing more arrives; the window passes. */
    fake_seconds += 61;

    g_assert_false(clawt_link_server_is_contested(fixture.server, "chief"));
    g_assert_cmpuint(clawt_link_server_count_evictions(fixture.server,
                                                       "chief"), ==, 0);

    /*
     * And the fence really did lift, rather than the reading alone going
     * quiet: the agent reconnects the way it always could have.
     */
    g_clear_pointer(&capture.added, g_free);
    g_assert_true(client_connect(&returning, fixture.socket_path));
    client_send(&returning,
        "{\"v\":1,\"kind\":\"control.hello\","
        "\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    answer = client_read(&returning, &kind);
    g_assert_nonnull(answer);
    g_assert_cmpstr(kind, ==, "control.welcome");

    /* Counting restarted rather than resuming where it left off. */
    g_assert_cmpuint(clawt_link_server_count_evictions(fixture.server,
                                                       "chief"), ==, 1);
    g_assert_false(clawt_link_server_is_contested(fixture.server, "chief"));

    client_close(&incumbent);
    for (round = 0; round < CONTEST_ROUNDS; round++)
        client_close(&rival[round]);
    client_close(&returning);

    g_free(contest.agent_id);
    capture_clear(&capture);
    fixture_teardown(&fixture);

    g_log_remove_handler("Clawtilla", warning_handler);
    g_log_set_always_fatal(previous_fatal);
}

/* A second hello on a live link would let a connection change identity
 * mid-stream, delivering one agent's queued messages to another. */
static void
test_second_hello_is_refused(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    g_autoptr(JsonObject) refusal = NULL;
    g_autofree gchar *kind = NULL;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&client, NULL);

    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"impostor\"}}");

    refusal = client_read(&client, &kind);
    g_assert_cmpstr(kind, ==, "control.error");
    g_assert_null(clawt_link_server_get_link(fixture.server, "impostor"));

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/* Hostile and malformed input must not take the link down. */
static void
test_malformed_frames_do_not_drop_the_link(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    guint i;
    static const gchar *hostile[] = {
        "{ not json",
        "[]",                                    /* not an object */
        "{\"v\":99,\"kind\":\"chat.message_out\"}", /* wrong version */
        "{\"v\":1}",                             /* no kind */
        "{\"v\":1,\"kind\":\"future.invention\",\"payload\":{}}",
        "",                                      /* empty line */
        NULL
    };

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_signal_connect(fixture.server, "message",
                     G_CALLBACK(on_server_message), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&client, NULL);

    for (i = 0; hostile[i] != NULL; i++)
        client_send(&client, hostile[i]);

    /* And a good message still gets through afterwards. */
    client_send(&client,
        "{\"v\":1,\"kind\":\"chat.message_out\",\"payload\":"
        "{\"room_id\":\"r\",\"body\":\"still here\"}}");

    g_assert_true(pump_until(have_body, &capture, 2000));
    g_assert_cmpstr(capture.last_body, ==, "still here");
    g_assert_cmpstr(capture.last_sender, ==, "chief");

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/*
 * A frame with no newline is refused as it passes the cap, before it is
 * buffered whole (VENTURE #741).
 *
 * The cap used to be compared with the length read_line_async() returned,
 * and that call grows its buffer until it finds a newline -- so a peer
 * writing bytes and never a newline made the daemon allocate all of them,
 * and the 413 came only once a newline did.  The link socket is bound
 * into every bwrap box and this is before any hello.  Asserted by the 413
 * arriving while the newline has still not been sent; then the rest of
 * the line is skipped and the link carries on.
 */
/* The refusal is a warning, by design: counted here rather than fatal. */
static void
count_frame_refusal(const gchar    *domain,
                    GLogLevelFlags  level,
                    const gchar    *message,
                    gpointer        user_data)
{
    guint *refusals = user_data;

    (void)domain;
    (void)level;

    if (strstr(message, "refusing a frame of more than") != NULL)
        (*refusals)++;
    else
        g_test_fail_printf("unexpected warning: %s", message);
}

static void
test_an_endless_frame_is_refused_before_its_newline(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *chunk = NULL;
    ReadResult read = { NULL, 0, FALSE };
    GSocket *socket;
    JsonObject *envelope;
    JsonObject *payload;
    gsize sent = 0;
    guint turn;
    guint refusals = 0;
    guint handler;
    GLogLevelFlags fatal;

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);
    handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                                count_frame_refusal, &refusals);

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));
    g_assert_true(client_connect(&client, fixture.socket_path));

    g_data_input_stream_read_line_async(client.input, G_PRIORITY_DEFAULT,
                                        NULL, on_client_line, &read);

    /*
     * Non-blocking, with the loop turned between writes: the link reads
     * on this very context, so a blocking write would deadlock the test.
     * Bounded at two megabytes past the cap.
     */
    socket = g_socket_connection_get_socket(client.connection);
    g_socket_set_blocking(socket, FALSE);
    chunk = g_malloc(64 * 1024);
    memset(chunk, 'a', 64 * 1024);

    for (turn = 0; turn < 200000 && !read.done; turn++) {
        if (sent < (gsize)(10 * 1024 * 1024)) {
            gssize wrote = g_socket_send(socket, chunk, 64 * 1024, NULL,
                                         &error);

            if (wrote > 0)
                sent += (gsize)wrote;

            g_clear_error(&error);
        } else {
            g_usleep(100);
        }

        g_main_context_iteration(NULL, FALSE);
    }

    g_assert_true(read.done);
    g_assert_nonnull(read.line);
    g_assert_true(json_parser_load_from_data(parser, read.line, -1, NULL));
    envelope = json_node_get_object(json_parser_get_root(parser));
    g_assert_cmpstr(json_object_get_string_member(envelope, "kind"), ==,
                    "control.error");
    payload = json_object_get_object_member(envelope, "payload");
    g_assert_cmpint(json_object_get_int_member(payload, "code"), ==, 413);
    g_free(read.line);

    /* The rest of that line is skipped; the next frame is read. */
    g_socket_set_blocking(socket, TRUE);
    client_send(&client,
        "tail\n{\"v\":1,\"kind\":\"control.hello\",\"payload\":"
        "{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 3000));
    g_assert_cmpstr(capture.added, ==, "chief");

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
    g_log_remove_handler(G_LOG_DOMAIN, handler);
    g_log_set_always_fatal(fatal);
    g_assert_cmpuint(refusals, ==, 1);
}

/*
 * Stopping the server hangs up on every link that has not said hello, not
 * on every other one (VENTURE #1002).
 *
 * Closing a link takes it out of the pending list, and the stop walked
 * that very list by index.  Read from the peers' side, with the server
 * still referenced: what is left open here is a link nobody closed.
 */
static void
test_stop_closes_every_pending_link(void)
{
    Fixture fixture = { 0 };
    Client clients[4] = { { 0 } };
    ReadResult reads[4] = { { NULL, 0, FALSE } };
    g_autoptr(GError) error = NULL;
    guint i;

    fixture_setup(&fixture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));
    for (i = 0; i < G_N_ELEMENTS(clients); i++) {
        g_assert_true(client_connect(&clients[i], fixture.socket_path));
        /* Refused, being no hello, or not: either way it has been accepted. */
        client_send(&clients[i], "{\"kind\":\"nothing-known\"}");
        g_data_input_stream_read_line_async(clients[i].input, G_PRIORITY_DEFAULT,
                                            NULL, on_client_line, &reads[i]);
        pump_until(read_is_done, &reads[i], 50);
    }

    clawt_link_server_stop(fixture.server);

    for (i = 0; i < G_N_ELEMENTS(clients); i++) {
        while (TRUE) {
            g_assert_true(pump_until(read_is_done, &reads[i], 5000));
            if (reads[i].line == NULL)
                break;
            g_clear_pointer(&reads[i].line, g_free);
            reads[i].done = FALSE;
            g_data_input_stream_read_line_async(clients[i].input, G_PRIORITY_DEFAULT,
                                                NULL, on_client_line, &reads[i]);
        }
        client_close(&clients[i]);
    }
    fixture_teardown(&fixture);
}

/*
 * A connection that never says hello is closed (VENTURE #828).
 *
 * Keepalives reach identified links only, so it used to be held in the
 * server's pending list for as long as the peer kept the socket open.
 */
static void
test_a_silent_connection_is_closed(void)
{
    Fixture fixture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    ReadResult read = { NULL, 0, FALSE };

    fixture_setup(&fixture);
    clawt_link_server_set_hello_timeout(fixture.server, 100);
    g_assert_true(clawt_link_server_start(fixture.server, &error));
    g_assert_true(client_connect(&client, fixture.socket_path));

    g_data_input_stream_read_line_async(client.input, G_PRIORITY_DEFAULT,
                                        NULL, on_client_line, &read);

    /* A bye, perhaps, and then end of stream: the daemon hung up on us. */
    g_assert_true(pump_until(read_is_done, &read, 5000));

    if (read.line != NULL) {
        g_assert_nonnull(strstr(read.line, "no hello"));
        g_clear_pointer(&read.line, g_free);
        read.done = FALSE;
        g_data_input_stream_read_line_async(client.input, G_PRIORITY_DEFAULT,
                                            NULL, on_client_line, &read);
        g_assert_true(pump_until(read_is_done, &read, 5000));
    }

    g_assert_null(read.line);

    client_close(&client);
    fixture_teardown(&fixture);
}

/*
 * And one that does say hello in time is not closed by the deadline it
 * was given while pending.
 */
static void
test_a_link_that_said_hello_outlives_the_deadline(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    gint64 until;

    fixture_setup(&fixture);
    clawt_link_server_set_hello_timeout(fixture.server, 100);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_signal_connect(fixture.server, "link-removed",
                     G_CALLBACK(on_link_removed), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));
    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&client, NULL);

    until = g_get_monotonic_time() + 400 * 1000;
    while (g_get_monotonic_time() < until) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }

    g_assert_null(capture.removed);
    g_assert_cmpuint(clawt_link_server_count_links(fixture.server), ==, 1);

    client_close(&client);

    /* Torn down first: the stop reports the link removed into @capture. */
    fixture_teardown(&fixture);
    capture_clear(&capture);
}

/* A disconnect must be noticed, or messages route into a dead socket. */
static void
test_disconnect_removes_the_link(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_signal_connect(fixture.server, "link-removed",
                     G_CALLBACK(on_link_removed), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&client, NULL);

    client_close(&client);

    g_assert_true(pump_until(have_removed, &capture, 3000));
    g_assert_cmpstr(capture.removed, ==, "chief");
    g_assert_cmpuint(clawt_link_server_count_links(fixture.server), ==, 0);

    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/* Delivery reaches the agent as a chat.message_in frame. */
static void
test_deliver_reaches_the_agent(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    g_autoptr(JsonObject) delivered = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&client, NULL);

    g_assert_true(clawt_link_deliver(
        clawt_link_server_get_link(fixture.server, "chief"),
        "standup", "researcher", "Researcher", "summary attached", NULL,
        NULL, &error));
    g_assert_no_error(error);

    delivered = client_read(&client, &kind);
    g_assert_cmpstr(kind, ==, "chat.message_in");

    payload = json_object_get_object_member(delivered, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "body"),
                    ==, "summary attached");
    g_assert_cmpstr(json_object_get_string_member(payload, "sender"),
                    ==, "researcher");

    /*
     * No hint was given, so no member appears: the frame only carries
     * session_peer when it differs from the sender, and a member that
     * is always present stops reading as the exception it marks.
     */
    g_assert_false(json_object_has_member(payload, "session_peer"));

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/*
 * A delivery that names the conversation carries it on the frame.
 *
 * The whole reason the member exists: a settle notice is *from*
 * "clawtilla" but *about* the conversation with a peer or the
 * operator, and libreclaw keys sessions on (room, sender) -- keyed on
 * its literal sender, the notice matched nothing and libreclaw
 * allocated a 24-line context per (room, system) pair that then
 * messaged the operator knowing nothing.  The sender must stay who
 * wrote it; only the routing hint changes.
 */
static void
test_deliver_carries_the_session_peer(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    g_autoptr(JsonObject) delivered = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&client, NULL);

    g_assert_true(clawt_link_deliver(
        clawt_link_server_get_link(fixture.server, "chief"),
        "dm:chief:user", "clawtilla", NULL,
        "[clawtilla] Task task-1 is finished.", "task-1",
        "user", &error));
    g_assert_no_error(error);

    delivered = client_read(&client, &kind);
    g_assert_cmpstr(kind, ==, "chat.message_in");

    payload = json_object_get_object_member(delivered, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "sender"),
                    ==, "clawtilla");
    g_assert_cmpstr(json_object_get_string_member(payload, "session_peer"),
                    ==, "user");

    /* Equal to the sender it would be noise; the link drops it. */
    g_assert_true(clawt_link_deliver(
        clawt_link_server_get_link(fixture.server, "chief"),
        "dm:chief:user", "user", NULL, "hello", NULL,
        "user", &error));
    g_assert_no_error(error);

    g_clear_pointer(&delivered, json_object_unref);
    g_clear_pointer(&kind, g_free);
    delivered = client_read(&client, &kind);
    payload = json_object_get_object_member(delivered, "payload");
    g_assert_false(json_object_has_member(payload, "session_peer"));

    /* plain delivery: neither of libreclaw 0.28.0's members */
    g_assert_false(json_object_has_member(payload, "model"));
    g_assert_false(json_object_has_member(payload, "overrides"));

    /* a model for the turn, and a peer's text that may not carry $OVERRIDE */
    g_assert_true(clawt_link_deliver_full(
        clawt_link_server_get_link(fixture.server, "chief"),
        "dm:chief:kudu", "kudu", NULL, "check the price", NULL,
        NULL, "haiku", FALSE, &error));
    g_assert_no_error(error);

    g_clear_pointer(&delivered, json_object_unref);
    g_clear_pointer(&kind, g_free);
    delivered = client_read(&client, &kind);
    payload = json_object_get_object_member(delivered, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "model"), ==, "haiku");
    g_assert_true(json_object_has_member(payload, "overrides"));
    g_assert_false(json_object_get_boolean_member(payload, "overrides"));

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/*
 * A session room names its libreclaw session on the frame.  A dm room
 * does not: chiefs stay on one main session.  Two session rooms on one
 * agent are two keys.  An agent whose hello did not list session_key
 * is never sent the member (VENTURE #150, R1).
 *
 * The key is clawtilla:<room>:user.  lc_session_key_parse takes the
 * channel up to the first colon and the sender after the last, so the
 * room is everything between -- session:<agent>:<sid> -- and the
 * operator's sender id in this tree is "user".
 */
static void
test_session_room_carries_a_session_key(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    g_autoptr(JsonObject) delivered = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *payload;
    ClawtLink *link;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{"
        "\"agent_id\":\"chief\","
        "\"features\":[\"session_key\",\"session_drop\",\"steer\"]}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&client, NULL);
    link = clawt_link_server_get_link(fixture.server, "chief");

    g_assert_true(clawt_link_deliver(
        link, "session:chief:sidone", "user", NULL, "fact about A",
        NULL, NULL, &error));
    g_assert_no_error(error);

    delivered = client_read(&client, &kind);
    g_assert_cmpstr(kind, ==, "chat.message_in");
    payload = json_object_get_object_member(delivered, "payload");
    g_assert_true(json_object_has_member(payload, "session_key"));
    g_assert_cmpstr(json_object_get_string_member(payload, "session_key"),
                    ==, "clawtilla:session:chief:sidone:user");

    g_assert_true(clawt_link_deliver(
        link, "session:chief:sidtwo", "researcher", NULL, "fact about B",
        NULL, NULL, &error));
    g_assert_no_error(error);

    g_clear_pointer(&delivered, json_object_unref);
    g_clear_pointer(&kind, g_free);
    delivered = client_read(&client, &kind);
    payload = json_object_get_object_member(delivered, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "session_key"),
                    ==, "clawtilla:session:chief:sidtwo:user");

    /* The main room keeps today's resolution: no explicit key. */
    g_assert_true(clawt_link_deliver(
        link, "dm:chief:user", "user", NULL, "the main session",
        NULL, NULL, &error));
    g_assert_no_error(error);

    g_clear_pointer(&delivered, json_object_unref);
    g_clear_pointer(&kind, g_free);
    delivered = client_read(&client, &kind);
    payload = json_object_get_object_member(delivered, "payload");
    g_assert_false(json_object_has_member(payload, "session_key"));

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/* Without the feature the member stays off, even for a session room. */
static void
test_session_key_is_omitted_without_the_feature(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    g_autoptr(JsonObject) delivered = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{"
        "\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&client, NULL);

    g_assert_true(clawt_link_deliver(
        clawt_link_server_get_link(fixture.server, "chief"),
        "session:chief:sidone", "user", NULL, "still one session",
        NULL, NULL, &error));
    g_assert_no_error(error);

    delivered = client_read(&client, &kind);
    payload = json_object_get_object_member(delivered, "payload");
    g_assert_false(json_object_has_member(payload, "session_key"));

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

static void
deliver_a_task(const gchar *features, JsonObject **out_payload,
               Fixture *fixture, Capture *capture, Client *client)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    g_autofree gchar *hello = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *delivered;

    fixture_setup(fixture);
    g_signal_connect(fixture->server, "link-added",
                     G_CALLBACK(on_link_added), capture);
    g_assert_true(clawt_link_server_start(fixture->server, &error));

    g_assert_true(client_connect(client, fixture->socket_path));
    hello = g_strdup_printf(
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{"
        "\"agent_id\":\"chief\",\"features\":[%s]}}", features);
    client_send(client, hello);
    g_assert_true(pump_until(have_added, capture, 2000));
    welcome = client_read(client, NULL);

    g_assert_true(clawt_link_deliver_task(
        clawt_link_server_get_link(fixture->server, "chief"),
        "dm:chief:user", "user", NULL, "do the thing", "task-01a",
        NULL, NULL, FALSE, NULL, FALSE, "task-01a",
        "/sys/fs/cgroup/x/clawtilla-task-task-01a", &error));
    g_assert_no_error(error);

    delivered = client_read(client, &kind);
    g_assert_cmpstr(kind, ==, "chat.message_in");
    *out_payload = json_object_ref(
        json_object_get_object_member(delivered, "payload"));
    json_object_unref(delivered);
}

static void
test_a_task_turn_names_its_task_and_cgroup(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(JsonObject) payload = NULL;

    deliver_a_task("\"task_scope\"", &payload, &fixture, &capture, &client);
    g_assert_cmpstr(json_object_get_string_member(payload, "task_id"), ==,
                    "task-01a");
    g_assert_cmpstr(json_object_get_string_member(payload, "task_cgroup"),
                    ==, "/sys/fs/cgroup/x/clawtilla-task-task-01a");
    g_assert_true(clawt_link_get_can_task_scope(
        clawt_link_server_get_link(fixture.server, "chief")));

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

static void
test_task_cgroup_needs_the_feature(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(JsonObject) payload = NULL;

    deliver_a_task("", &payload, &fixture, &capture, &client);
    g_assert_cmpstr(json_object_get_string_member(payload, "task_id"), ==,
                    "task-01a");
    g_assert_false(json_object_has_member(payload, "task_cgroup"));

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/*
 * session.reset is one chat.session_drop, and the frame names that
 * session's key only (VENTURE #150, R3).  The other session is not on
 * the frame, so a drop of one cannot be a drop of both.
 */
static void
test_session_drop_names_that_sessions_key(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    g_autoptr(JsonObject) dropped = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *payload;
    ClawtLink *link;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{"
        "\"agent_id\":\"chief\","
        "\"features\":[\"session_key\",\"session_drop\",\"steer\"]}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&client, NULL);
    link = clawt_link_server_get_link(fixture.server, "chief");

    g_assert_true(clawt_link_session_drop(
        link, "clawtilla:session:chief:sidone:user", "drop-one", &error));
    g_assert_no_error(error);

    dropped = client_read(&client, &kind);
    g_assert_cmpstr(kind, ==, "chat.session_drop");
    g_assert_cmpstr(json_object_get_string_member(dropped, "id"),
                    ==, "drop-one");
    payload = json_object_get_object_member(dropped, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "session_key"),
                    ==, "clawtilla:session:chief:sidone:user");
    g_assert_false(json_object_has_member(payload, "session_key") &&
                   g_strcmp0(json_object_get_string_member(payload,
                                                           "session_key"),
                             "clawtilla:session:chief:sidtwo:user") == 0);

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/*
 * A typing frame has to reach whoever is watching the server.
 *
 * ClawtLink parsed chat.typing and emitted ::typing from the very first
 * version, and nothing connected to it -- so an agent that spent two
 * minutes on a turn looked exactly like one that had died, and the GTK
 * window had no way to say which.  The relay is the whole path: frame ->
 * link -> server -> subscriber.
 */
static void
test_typing_reaches_the_server(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_signal_connect(fixture.server, "typing",
                     G_CALLBACK(on_server_typing), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&client, NULL);

    client_send(&client,
        "{\"v\":1,\"kind\":\"chat.typing\","
        "\"payload\":{\"room_id\":\"standup\",\"typing\":true}}");
    g_assert_true(pump_until(have_typing, &capture, 2000));
    g_assert_cmpstr(capture.typing_agent, ==, "chief");
    g_assert_true(capture.typing);

    /* And the drop, which is what stops the spinner. */
    capture.typing_seen = FALSE;
    client_send(&client,
        "{\"v\":1,\"kind\":\"chat.typing\","
        "\"payload\":{\"room_id\":\"standup\",\"typing\":false}}");
    g_assert_true(pump_until(have_typing, &capture, 2000));
    g_assert_false(capture.typing);

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

static void
on_turn_session(ClawtLink *link, const gchar *room_id, const gchar *id,
                gpointer user_data)
{
    (void)link;
    (void)room_id;

    g_ptr_array_add(user_data, g_strdup(id));
}

/*
 * The session id comes back on that CLI's command line when the turn is
 * resumed, and what says it is the agent: one that is an option there, or
 * is not one word, is not taken.
 */
static void
test_a_session_id_is_no_option(void)
{
    static const gchar *const ids[] = {
        "--dangerously-skip-permissions", "-c", "", "two words", "a\\nb",
        "caf\303\251", "0f2c9b1e-5a77-4f7e-9d3a-0c6d1b2e3f40", "ses_4fQ.1:2"
    };
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(GPtrArray) heard = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    guint i;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_signal_connect(fixture.server, "typing",
                     G_CALLBACK(on_server_typing), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    g_assert_true(client_connect(&client, fixture.socket_path));
    client_send(&client,
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{\"agent_id\":\"chief\"}}");
    g_assert_true(pump_until(have_added, &capture, 2000));
    welcome = client_read(&client, NULL);
    g_signal_connect(clawt_link_server_get_link(fixture.server, "chief"),
                     "turn-session", G_CALLBACK(on_turn_session), heard);

    for (i = 0; i < G_N_ELEMENTS(ids); i++) {
        g_autofree gchar *frame = g_strdup_printf(
            "{\"v\":1,\"kind\":\"chat.typing\",\"payload\":{"
            "\"room_id\":\"standup\",\"typing\":true,"
            "\"cli_session\":\"%s\"}}", ids[i]);

        capture.typing_seen = FALSE;
        client_send(&client, frame);
        g_assert_true(pump_until(have_typing, &capture, 2000));
    }

    g_assert_cmpuint(heard->len, ==, 2);
    g_assert_cmpstr(g_ptr_array_index(heard, 0), ==, ids[6]);
    g_assert_cmpstr(g_ptr_array_index(heard, 1), ==, ids[7]);

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/*
 * The one that matters: a real libreclaw channel against a real link
 * server.  Both were written from the same protocol description, which is
 * exactly where two plausible readings diverge without either side's own
 * tests noticing.
 */
static void
test_real_channel_talks_to_the_server(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(GError) error = NULL;

    fixture_setup(&fixture);
    g_signal_connect(fixture.server, "link-added",
                     G_CALLBACK(on_link_added), &capture);
    g_signal_connect(fixture.server, "message",
                     G_CALLBACK(on_server_message), &capture);
    g_assert_true(clawt_link_server_start(fixture.server, &error));

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_agent_name(channel, "Chief of Staff");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);

    /* The handshake completes without either side being told what to expect. */
    g_assert_true(pump_until(have_added, &capture, 3000));
    g_assert_cmpstr(capture.added, ==, "chief");

    /* The agent's own name reached the server through the handshake. */
    g_assert_cmpstr(
        clawt_link_get_agent_name(
            clawt_link_server_get_link(fixture.server, "chief")),
        ==, "Chief of Staff");

    /* Agent -> daemon. */
    {
        g_autoptr(LcOutboundMessage) message =
            lc_outbound_message_new("clawtilla", "standup", NULL,
                                    "reporting in", NULL, NULL);

        lc_channel_send_message_async(LC_CHANNEL(channel), message, NULL,
                                      NULL, NULL);
        g_assert_true(pump_until(have_body, &capture, 3000));
        g_assert_cmpstr(capture.last_body, ==, "reporting in");
        g_assert_cmpstr(capture.last_sender, ==, "chief");
    }

    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/* ── How a turn is to be run, its reply as it is written, and ending it ── */

typedef struct {
    GString *deltas;
    gchar   *cancelled;
} Spoken;

static void
on_delta(ClawtLinkServer *server, const gchar *agent, const gchar *room,
         const gchar *message, const gchar *kind, gint block,
         const gchar *text, gpointer user_data)
{
    Spoken *spoken = user_data;

    (void)server;
    g_string_append_printf(spoken->deltas, "%s/%s/%s/%s/%d/%s;", agent, room,
                           message, kind, block, text != NULL ? text : "-");
}

static void
on_cancelled(ClawtLinkServer *server, const gchar *agent, const gchar *id,
             const gchar *room, const gchar *message, const gchar *outcome,
             gpointer user_data)
{
    Spoken *spoken = user_data;

    (void)server;
    g_free(spoken->cancelled);
    spoken->cancelled = g_strdup_printf("%s/%s/%s/%s/%s", agent, id, room,
                                        message, outcome);
}

static gboolean
have_cancelled(gpointer data)
{
    return ((Spoken *)data)->cancelled != NULL;
}

/* Says hello with @features and hands over one shaped turn. */
static JsonObject *
deliver_shaped(const gchar *features, Fixture *fixture, Capture *capture,
               Client *client, const ClawtTurnShape *shape)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) welcome = NULL;
    g_autoptr(JsonObject) delivered = NULL;
    g_autofree gchar *hello = NULL;
    g_autofree gchar *kind = NULL;

    fixture_setup(fixture);
    g_signal_connect(fixture->server, "link-added",
                     G_CALLBACK(on_link_added), capture);
    g_assert_true(clawt_link_server_start(fixture->server, &error));
    g_assert_true(client_connect(client, fixture->socket_path));
    hello = g_strdup_printf(
        "{\"v\":1,\"kind\":\"control.hello\",\"payload\":{"
        "\"agent_id\":\"chief\",\"features\":[%s]}}", features);
    client_send(client, hello);
    g_assert_true(pump_until(have_added, capture, 2000));
    welcome = client_read(client, NULL);

    g_assert_true(clawt_link_deliver_turn(
        clawt_link_server_get_link(fixture->server, "chief"),
        "call:1", "user", NULL, "what time is it", NULL, NULL, NULL, FALSE,
        "m-1", FALSE, NULL, NULL, NULL, shape, &error));
    g_assert_no_error(error);

    delivered = client_read(client, &kind);
    g_assert_cmpstr(kind, ==, "chat.message_in");
    return json_object_ref(json_object_get_object_member(delivered,
                                                         "payload"));
}

static ClawtTurnShape *
spoken_shape(void)
{
    ClawtTurnShape *shape = clawt_turn_shape_new();
    JsonObject *picture = json_object_new();

    shape->deltas = TRUE;
    shape->keep_process = TRUE;
    shape->effort = g_strdup("low");
    shape->images = json_array_new();
    json_object_set_string_member(picture, "path", "/tmp/look.jpg");
    json_array_add_object_element(shape->images, picture);
    return shape;
}

static void
on_channel_turn(ClawtLinkServer *server, const gchar *agent_id,
                const gchar *turn_id, const gchar *room_id,
                const gchar *sender, gpointer user_data)
{
    (void)server;
    g_string_append_printf(user_data, "%s/%s/%s/%s;", agent_id, turn_id,
                           room_id != NULL ? room_id : "over",
                           sender != NULL ? sender : "-");
}

static void
on_channel_waiting(ClawtLinkServer *server, const gchar *agent_id,
                   const gchar *turn_id, gpointer user_data)
{
    (void)server;
    g_string_append_printf(user_data, "%s/%s/waits;", agent_id, turn_id);
}

static gboolean
have_an_end(gpointer user_data)
{
    return strstr(((GString *)user_data)->str, "/over/") != NULL;
}

/*
 * A turn on another channel of the agent's is passed on as its message
 * waits, as it begins and as it ends; a frame that begins one nowhere, on
 * this link itself or without a name is not.
 */
static void
test_a_turn_on_another_channel(void)
{
    static const gchar *const nothing[] = {
        "{\"v\":1,\"kind\":\"chat.turn\"}",
        "{\"v\":1,\"kind\":\"chat.turn\",\"payload\":{\"running\":true,"
        "\"room_id\":\"!a:x\",\"channel\":\"matrix\"}}",
        "{\"v\":1,\"kind\":\"chat.turn\",\"payload\":{\"turn\":\"n\","
        "\"running\":true,\"channel\":\"matrix\"}}",
        "{\"v\":1,\"kind\":\"chat.turn\",\"payload\":{\"turn\":\"n\","
        "\"running\":true,\"room_id\":\"dm:a:b\","
        "\"channel\":\"clawtilla\"}}",
        "{\"v\":1,\"kind\":\"chat.turn\",\"payload\":{\"turn\":\"n\","
        "\"running\":false,\"waiting\":true,\"room_id\":\"dm:a:b\","
        "\"channel\":\"clawtilla\"}}",
        "{\"v\":1,\"kind\":\"chat.turn\",\"payload\":{\"waiting\":true,"
        "\"channel\":\"matrix\"}}"
    };
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(ClawtTurnShape) shape = spoken_shape();
    g_autoptr(JsonObject) payload = NULL;
    g_autoptr(GString) heard = g_string_new(NULL);
    guint i;

    payload = deliver_shaped("\"reply_deltas\"", &fixture, &capture,
                             &client, shape);
    g_signal_connect(fixture.server, "channel-turn",
                     G_CALLBACK(on_channel_turn), heard);
    g_signal_connect(fixture.server, "channel-waiting",
                     G_CALLBACK(on_channel_waiting), heard);

    for (i = 0; i < G_N_ELEMENTS(nothing); i++)
        client_send(&client, nothing[i]);
    client_send(&client, "{\"v\":1,\"kind\":\"chat.turn\",\"payload\":{"
        "\"turn\":\"t-1\",\"running\":false,\"waiting\":true,"
        "\"channel\":\"matrix\",\"sender\":\"@p:x\"}}");
    client_send(&client, "{\"v\":1,\"kind\":\"chat.turn\",\"payload\":{"
        "\"turn\":\"t-1\",\"running\":true,\"room_id\":\"!a:x\","
        "\"channel\":\"matrix\",\"sender\":\"@p:x\"}}");
    client_send(&client, "{\"v\":1,\"kind\":\"chat.turn\",\"payload\":{"
        "\"turn\":\"t-1\",\"running\":false}}");
    g_assert_true(pump_until(have_an_end, heard, 2000));
    g_assert_cmpstr(heard->str, ==,
                    "chief/t-1/waits;chief/t-1/!a:x/@p:x;chief/t-1/over/-;");

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

static void
test_a_shaped_turn(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    Spoken spoken = { 0 };
    g_autoptr(ClawtTurnShape) first = spoken_shape();
    g_autoptr(ClawtTurnShape) shape = clawt_turn_shape_copy(first);
    g_autoptr(JsonObject) payload = NULL;
    g_autoptr(JsonObject) asked = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *kind = NULL;
    ClawtLink *link;

    payload = deliver_shaped("\"reply_deltas\",\"turn_cancel\"", &fixture,
                             &capture, &client, shape);
    g_assert_true(json_object_get_boolean_member(payload, "deltas"));
    g_assert_true(json_object_get_boolean_member(payload, "keep_process"));
    g_assert_cmpstr(json_object_get_string_member(payload, "effort"), ==,
                    "low");
    g_assert_cmpstr(json_object_get_string_member(
        json_array_get_object_element(
            json_object_get_array_member(payload, "images"), 0), "path"),
        ==, "/tmp/look.jpg");

    /* The reply as it is written; a piece that names no message is not. */
    spoken.deltas = g_string_new(NULL);
    g_signal_connect(fixture.server, "delta", G_CALLBACK(on_delta), &spoken);
    g_signal_connect(fixture.server, "cancelled", G_CALLBACK(on_cancelled),
                     &spoken);
    client_send(&client, "{\"v\":1,\"kind\":\"chat.delta\",\"payload\":{"
        "\"room_id\":\"call:1\",\"message_id\":\"m-1\",\"seq\":1,"
        "\"kind\":\"tool\",\"text\":\"Bash\"}}");
    client_send(&client, "{\"v\":1,\"kind\":\"chat.delta\",\"payload\":{"
        "\"room_id\":\"call:1\",\"seq\":2,\"kind\":\"text\","
        "\"text\":\"lost\"}}");
    client_send(&client, "{\"v\":1,\"kind\":\"chat.delta\",\"payload\":{"
        "\"room_id\":\"call:1\",\"message_id\":\"m-1\",\"seq\":3,"
        "\"kind\":\"text\",\"block\":2,\"text\":\"Noon.\"}}");

    /* Ending the turn is asked by name and answered by name. */
    link = clawt_link_server_get_link(fixture.server, "chief");
    g_assert_true(clawt_link_get_can_deltas(link));
    g_assert_true(clawt_link_cancel_turn(link, "call:1", "m-1", "x-3",
                                         &error));
    g_assert_no_error(error);
    asked = client_read(&client, &kind);
    g_assert_cmpstr(kind, ==, "chat.cancel");
    g_assert_cmpstr(json_object_get_string_member(asked, "id"), ==, "x-3");
    g_assert_cmpstr(json_object_get_string_member(
        json_object_get_object_member(asked, "payload"), "message_id"),
        ==, "m-1");
    client_send(&client, "{\"v\":1,\"kind\":\"chat.cancelled\","
        "\"id\":\"x-3\",\"payload\":{\"room_id\":\"call:1\","
        "\"message_id\":\"m-1\",\"outcome\":\"cancelled\"}}");
    g_assert_true(pump_until(have_cancelled, &spoken, 2000));
    g_assert_cmpstr(spoken.cancelled, ==, "chief/x-3/call:1/m-1/cancelled");
    g_assert_cmpstr(spoken.deltas->str, ==,
                    "chief/call:1/m-1/tool/0/Bash;"
                    "chief/call:1/m-1/text/2/Noon.;");

    g_free(spoken.cancelled);
    g_string_free(spoken.deltas, TRUE);
    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

/* An agent that never said it can is neither asked nor listened to. */
static void
test_a_shaped_turn_needs_the_features(void)
{
    Fixture fixture = { 0 };
    Capture capture = { 0 };
    Client client = { 0 };
    g_autoptr(ClawtTurnShape) shape = spoken_shape();
    g_autoptr(JsonObject) payload = NULL;
    g_autoptr(GError) error = NULL;
    ClawtLink *link;

    payload = deliver_shaped("", &fixture, &capture, &client, shape);
    g_assert_false(json_object_has_member(payload, "deltas"));

    link = clawt_link_server_get_link(fixture.server, "chief");
    g_assert_false(clawt_link_get_can_deltas(link));
    g_assert_false(clawt_link_get_can_cancel_turn(link));
    g_assert_false(clawt_link_cancel_turn(link, "call:1", NULL, NULL, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);

    client_close(&client);
    capture_clear(&capture);
    fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/link/typing-reaches-the-server",
                    test_typing_reaches_the_server);
    g_test_add_func("/link/a-session-id-is-no-option",
                    test_a_session_id_is_no_option);
    g_test_add_func("/link/server-starts", test_server_starts_and_restricts_the_socket);
    g_test_add_func("/link/stale-socket", test_stale_socket_is_cleared_but_live_one_is_not);
    g_test_add_func("/link/handshake", test_handshake_registers_the_agent);
    g_test_add_func("/link/bad-token", test_bad_token_is_refused);
    g_test_add_func("/link/message-before-hello", test_message_before_hello_is_refused);
    g_test_add_func("/link/a-failed-reply-says-why", test_a_failed_reply_says_why);
    g_test_add_func("/link/reconnect-replaces", test_reconnect_replaces_the_previous_link);
    g_test_add_func("/link/second-hello", test_second_hello_is_refused);
    g_test_add_func("/link/contested-id-is-fenced",
                    test_a_contested_id_is_fenced_rather_than_flapped);
    g_test_add_func("/link/ordinary-reconnect-is-not-contested",
                    test_an_ordinary_reconnect_is_not_contested);
    g_test_add_func("/link/ended-contest-is-not-reported",
                    test_a_contest_that_has_ended_is_no_longer_reported);
    g_test_add_func("/link/malformed-frames", test_malformed_frames_do_not_drop_the_link);
    g_test_add_func("/link/disconnect", test_disconnect_removes_the_link);
    g_test_add_func("/link/deliver", test_deliver_reaches_the_agent);
    g_test_add_func("/link/deliver-carries-the-session-peer",
                    test_deliver_carries_the_session_peer);
    g_test_add_func("/link/session-key-on-session-rooms",
                    test_session_room_carries_a_session_key);
    g_test_add_func("/link/session-key-needs-the-feature",
                    test_session_key_is_omitted_without_the_feature);
    g_test_add_func("/link/session-drop-names-that-sessions-key",
                    test_session_drop_names_that_sessions_key);
    g_test_add_func("/link/a-task-turn-names-its-task-and-cgroup",
                    test_a_task_turn_names_its_task_and_cgroup);
    g_test_add_func("/link/task-cgroup-needs-the-feature",
                    test_task_cgroup_needs_the_feature);
    g_test_add_func("/link/endless-frame-refused",
                    test_an_endless_frame_is_refused_before_its_newline);
    g_test_add_func("/link/stop-closes-every-pending",
                    test_stop_closes_every_pending_link);
    g_test_add_func("/link/silent-connection-closed",
                    test_a_silent_connection_is_closed);
    g_test_add_func("/link/hello-outlives-deadline",
                    test_a_link_that_said_hello_outlives_the_deadline);
    g_test_add_func("/link/shaped-turn", test_a_shaped_turn);
    g_test_add_func("/link/turn-on-another-channel",
                    test_a_turn_on_another_channel);
    g_test_add_func("/link/shaped-turn-needs-features",
                    test_a_shaped_turn_needs_the_features);
    g_test_add_func("/link/real-channel", test_real_channel_talks_to_the_server);

    return g_test_run();
}
