/*
 * test-desktop-relay.c - The policy in front of the guest's MCP server
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * gnome-desktop-mcp offers every tool it has to whoever connects; it has
 * never heard of computer.desktop.allow_input.  The relay is the only
 * place that grant is enforced for a guest desktop, so a hole here is a
 * silent widening of it -- an observe-only agent quietly able to type.
 */

#include <clawtilla.h>

#include <errno.h>
#include <signal.h>
#include <string.h>

#include <json-glib/json-glib.h>

#include "clawt-test-util.h"

#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include <unistd.h>

/* What the relay gives its server in FAKE_KEY.  It is nobody's. */
#define FAKE_VALUE "not-a-real-one-41c7"

/* An observe-only agent: it may look, and it may not touch. */
static GStrv
observing_only(void)
{
    const gchar *tools[] = { "screenshot", "list_windows", NULL };

    return g_strdupv((GStrv)tools);
}

static JsonObject *
parse(const gchar *text)
{
    JsonParser *parser = json_parser_new();
    JsonObject *object;

    g_assert_true(json_parser_load_from_data(parser, text, -1, NULL));

    object = json_object_ref(
        json_node_get_object(json_parser_get_root(parser)));
    g_object_unref(parser);

    return object;
}

static void
test_a_permitted_call_goes_through(void)
{
    g_auto(GStrv) permitted = observing_only();
    g_autofree gchar *refusal = NULL;
    const gchar *line =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"screenshot\",\"arguments\":{}}}";

    g_assert_true(clawt_desktop_relay_filter_outbound(line, permitted,
                                                      &refusal));
    g_assert_null(refusal);
}

/*
 * The whole reason this file exists.  Forwarding it would run it.
 */
static void
test_a_refused_call_is_not_forwarded(void)
{
    g_auto(GStrv) permitted = observing_only();
    g_autofree gchar *refusal = NULL;
    const gchar *line =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"send_key\",\"arguments\":{\"key\":\"a\"}}}";

    g_assert_false(clawt_desktop_relay_filter_outbound(line, permitted,
                                                       &refusal));
    g_assert_nonnull(refusal);

    {
        g_autoptr(JsonObject) reply = parse(refusal);
        JsonObject *error;

        /*
         * The id has to come back, and come back as the same JSON type.
         * A client matches replies to requests by it, and one that never
         * arrives is a client waiting for ever rather than one told no.
         */
        g_assert_true(json_object_has_member(reply, "id"));
        g_assert_cmpint(json_object_get_int_member(reply, "id"), ==, 7);

        g_assert_true(json_object_has_member(reply, "error"));
        error = json_object_get_object_member(reply, "error");

        /* And it says which grant would have allowed it. */
        g_assert_nonnull(strstr(
            json_object_get_string_member(error, "message"), "send_key"));
        g_assert_nonnull(strstr(
            json_object_get_string_member(error, "message"), "allow_input"));
    }
}

/*
 * A notification expects no answer, so there is nothing to refuse it
 * with.  Inventing a reply with no id to match would be a protocol error
 * of our own.
 */
static void
test_a_refused_notification_is_dropped_silently(void)
{
    g_auto(GStrv) permitted = observing_only();
    g_autofree gchar *refusal = NULL;
    const gchar *line =
        "{\"jsonrpc\":\"2.0\",\"method\":\"tools/call\","
        "\"params\":{\"name\":\"send_key\"}}";

    g_assert_false(clawt_desktop_relay_filter_outbound(line, permitted,
                                                       &refusal));
    g_assert_null(refusal);
}

/*
 * Everything that is not a tool call is somebody else's protocol.
 */
static void
test_other_methods_pass_untouched(void)
{
    g_auto(GStrv) permitted = observing_only();
    const gchar *lines[] = {
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}",
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}",
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}",
        NULL
    };
    gsize i;

    for (i = 0; lines[i] != NULL; i++)
        g_assert_true(clawt_desktop_relay_filter_outbound(lines[i], permitted,
                                                          NULL));
}

/*
 * A line the relay cannot read is refused, not passed on (VENTURE #739).
 *
 * This test used to assert the opposite, under a comment about forward
 * compatibility: "a message neither end has told us about is far more
 * likely to be a newer MCP than an attack".  It was an attack.  A refused
 * tools/call followed by a CR and one more character is not JSON to
 * json-glib, so nothing looked inside it -- and a Python MCP server reads
 * its stdin with universal newlines, splits the line at the CR and runs
 * the call.
 */
static void
test_unparseable_input_is_refused(void)
{
    g_auto(GStrv) permitted = observing_only();
    g_autofree gchar *refusal = NULL;
    g_autofree gchar *smuggled_refusal = NULL;
    g_autofree gchar *blank_refusal = NULL;
    const gchar *smuggled =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"click\"}}\rx";

    g_assert_false(clawt_desktop_relay_filter_outbound("not json at all",
                                                       permitted, &refusal));
    g_assert_nonnull(refusal);
    g_assert_nonnull(strstr(refusal, "-32700"));

    g_assert_false(clawt_desktop_relay_filter_outbound(smuggled, permitted,
                                                       &smuggled_refusal));
    g_assert_nonnull(smuggled_refusal);

    /* A bare JSON value is not a message either. */
    g_assert_false(clawt_desktop_relay_filter_outbound("\"tools/call\"",
                                                       permitted, NULL));

    /* A blank line has nothing in it to answer: dropped, silently. */
    g_assert_false(clawt_desktop_relay_filter_outbound(" \r", permitted,
                                                       &blank_refusal));
    g_assert_null(blank_refusal);
}

static gboolean
gate_allows_all(const gchar  *tool,
                JsonObject   *arguments,
                gchar       **denied,
                gpointer      user_data)
{
    guint *calls = user_data;

    (void)tool;
    (void)arguments;
    (void)denied;
    (*calls)++;

    return TRUE;
}

/*
 * The same hole at the policy, for every kind of policy and not only the
 * permitted list: a gate-only connector judged nothing it could not parse,
 * so the smuggled call reached the server without the gate ever being
 * asked.  A relay with no policy at all is a pipe and stays one.
 */
static void
test_policy_refuses_unparseable_lines(void)
{
    ClawtMcpRelayPolicy policy = { 0 };
    ClawtMcpRelayPolicy none = { 0 };
    guint calls = 0;
    const gchar *smuggled =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"delete_repo\"}}\rx";
    g_autofree gchar *to_server = NULL;
    g_autofree gchar *to_client = NULL;
    g_autofree gchar *blank_server = NULL;
    g_autofree gchar *blank_client = NULL;
    g_autofree gchar *pipe_server = NULL;
    g_autofree gchar *pipe_client = NULL;

    policy.gate = gate_allows_all;
    policy.gate_data = &calls;

    clawt_mcp_relay_policy_outbound(&policy, smuggled, &to_server,
                                    &to_client);
    g_assert_null(to_server);
    g_assert_nonnull(to_client);
    g_assert_nonnull(strstr(to_client, "-32700"));

    clawt_mcp_relay_policy_outbound(&policy, "", &blank_server,
                                    &blank_client);
    g_assert_null(blank_server);
    g_assert_null(blank_client);
    g_assert_cmpuint(calls, ==, 0);

    clawt_mcp_relay_policy_outbound(&none, smuggled, &pipe_server,
                                    &pipe_client);
    g_assert_cmpstr(pipe_server, ==, smuggled);
    g_assert_null(pipe_client);
}

/*
 * A CR inside a *valid* object (VENTURE #845, the hole #739 left).  JSON
 * allows CR between tokens, so json-glib reads the line below as one
 * ping and every check judges the ping; a Python server splits it at the
 * CRs and runs the forbidden call in the middle.  Refused at the filter
 * and at the policy, for a gate-only policy as much as a permitted list,
 * with the gate never asked -- and a CRLF ending, which carries nothing
 * after it, still goes through.
 */
static void
test_a_cr_inside_a_valid_object_is_refused(void)
{
    g_auto(GStrv) permitted = observing_only();
    ClawtMcpRelayPolicy gated = { 0 };
    ClawtMcpRelayPolicy filtered = { 0 };
    guint calls = 0;
    const gchar *smuggled =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\",\"x\":\r"
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"click\",\"arguments\":{}}}\r}";
    const gchar *crlf =
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"ping\"}\r";
    g_autofree gchar *refusal = NULL;
    g_autofree gchar *gated_server = NULL;
    g_autofree gchar *gated_client = NULL;
    g_autofree gchar *filtered_server = NULL;
    g_autofree gchar *filtered_client = NULL;
    g_autofree gchar *crlf_server = NULL;
    g_autofree gchar *crlf_client = NULL;

    /* json-glib really does read it as one object: the premise. */
    {
        g_autoptr(JsonObject) outer = parse(smuggled);

        g_assert_cmpstr(json_object_get_string_member(outer, "method"), ==,
                        "ping");
    }

    g_assert_false(clawt_desktop_relay_filter_outbound(smuggled, permitted,
                                                       &refusal));
    g_assert_nonnull(refusal);
    g_assert_nonnull(strstr(refusal, "-32700"));

    gated.gate = gate_allows_all;
    gated.gate_data = &calls;
    clawt_mcp_relay_policy_outbound(&gated, smuggled, &gated_server,
                                    &gated_client);
    g_assert_null(gated_server);
    g_assert_nonnull(gated_client);
    g_assert_nonnull(strstr(gated_client, "-32700"));

    filtered.filter = TRUE;
    filtered.permitted = permitted;
    clawt_mcp_relay_policy_outbound(&filtered, smuggled, &filtered_server,
                                    &filtered_client);
    g_assert_null(filtered_server);
    g_assert_nonnull(filtered_client);

    clawt_mcp_relay_policy_outbound(&gated, crlf, &crlf_server,
                                    &crlf_client);
    g_assert_cmpstr(crlf_server, ==, crlf);
    g_assert_null(crlf_client);
    g_assert_cmpuint(calls, ==, 0);
}

/*
 * A batch is not an unknown dialect, and this test used to say it was.
 *
 * It asserted that "[1, 2, 3]" is passed through, under a comment about
 * forward compatibility -- which is true of a shape that is not JSON and
 * false of a JSON array, because an array is where JSON-RPC puts
 * requests.  The filter looked for a top-level object, did not find one,
 * and let the line go to the child verbatim; so wrapping a refused
 * tools/call in two characters was the whole exploit, against the only
 * place allow_input is enforced for a guest desktop and the only place a
 * connector's tools: grant is enforced at all.
 *
 * The intention now is that a batch is refused whatever is in it, since
 * neither user of this relay needs batching and a filter that has to be
 * right about nested shapes will be wrong about one of them.
 */
static void
test_a_batch_is_refused(void)
{
    g_auto(GStrv) permitted = observing_only();
    g_autofree gchar *refusal = NULL;
    g_autofree gchar *harmless = NULL;
    const gchar *batched_click =
        "[{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"click\",\"arguments\":{\"x\":1}}}]";

    g_assert_false(clawt_desktop_relay_filter_outbound(batched_click,
                                                       permitted, &refusal));

    /*
     * With an answer, so the agent is told rather than left waiting.  A
     * batch has no single id to reply to, so JSON-RPC's null-id form is
     * what it gets.
     */
    g_assert_nonnull(refusal);
    g_assert_nonnull(strstr(refusal, "batched"));

    /*
     * Even a batch holding nothing objectionable: the point is that the
     * filter cannot vouch for what is inside one.
     */
    g_assert_false(clawt_desktop_relay_filter_outbound(
        "[{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}]",
        permitted, &harmless));

    g_assert_false(clawt_desktop_relay_filter_outbound("[1, 2, 3]",
                                                       permitted, NULL));
}

/*
 * An empty permission list refuses everything, rather than permitting it.
 * This is the case a bug arrives at -- a daemon that answered with no
 * tools, a field that did not parse -- and it has to fail closed.
 */
static void
test_no_permitted_tools_refuses_everything(void)
{
    const gchar *line =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"screenshot\"}}";

    g_assert_false(clawt_desktop_relay_filter_outbound(line, NULL, NULL));
}

/*
 * A tool that is advertised and then refused is worse than one that is
 * absent: the agent plans around it, calls it, and has to work out from
 * an error that it never had it.
 */
static void
test_tools_list_loses_the_refused_ones(void)
{
    g_auto(GStrv) permitted = observing_only();
    const gchar *line =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"tools\":["
        "{\"name\":\"screenshot\"},"
        "{\"name\":\"send_key\"},"
        "{\"name\":\"list_windows\"},"
        "{\"name\":\"spawn\"}]}}";
    g_autofree gchar *filtered =
        clawt_desktop_relay_filter_inbound(line, permitted);
    g_autoptr(JsonObject) reply = parse(filtered);
    JsonArray *tools;

    tools = json_object_get_array_member(
        json_object_get_object_member(reply, "result"), "tools");

    g_assert_cmpuint(json_array_get_length(tools), ==, 2);
    g_assert_null(strstr(filtered, "send_key"));
    g_assert_null(strstr(filtered, "spawn"));
    g_assert_nonnull(strstr(filtered, "screenshot"));
    g_assert_nonnull(strstr(filtered, "list_windows"));
}

/*
 * A result with nothing to remove is passed on byte for byte.  Re-rendering
 * it would reorder members and reformat numbers for no reason, and this
 * sits in the middle of a protocol that is not ours.
 */
static void
test_an_untouched_result_is_not_rewritten(void)
{
    const gchar *tools[] = { "screenshot", NULL };
    g_auto(GStrv) permitted = g_strdupv((GStrv)tools);
    const gchar *line =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"tools\":["
        "{\"name\":\"screenshot\",\"description\":\"take one\"}]}}";
    g_autofree gchar *filtered =
        clawt_desktop_relay_filter_inbound(line, permitted);

    g_assert_cmpstr(filtered, ==, line);
}

static void
test_a_reply_that_is_not_a_tool_list_is_untouched(void)
{
    g_auto(GStrv) permitted = observing_only();
    const gchar *line =
        "{\"jsonrpc\":\"2.0\",\"id\":9,\"result\":{\"content\":"
        "[{\"type\":\"text\",\"text\":\"send_key\"}]}}";
    g_autofree gchar *filtered =
        clawt_desktop_relay_filter_inbound(line, permitted);

    /*
     * Named a refused tool in its *text*, which is not the same thing as
     * offering it.  A filter matching on the whole line rather than on
     * the tool entries would corrupt a screenshot's caption.
     */
    g_assert_cmpstr(filtered, ==, line);
}

/*
 * The argv is a pure function so it can be asserted on without a
 * hypervisor, an SSH connection or a GNOME session.
 */
static void
test_no_desktop_means_no_command(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("scribe", CLAWT_VM_BACKEND_QEMU, NULL);
    g_auto(GStrv) argv =
        clawt_vm_computer_build_desktop_argv(CLAWT_VM_COMPUTER(computer));

    /*
     * NULL rather than a command that dials nowhere: the relay reports
     * that the VM cannot be reached, instead of starting an ssh that
     * fails a few seconds later inside somebody else's protocol.
     */
    g_assert_null(argv);
}

static void
test_the_command_reaches_the_session_account(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("scribe", CLAWT_VM_BACKEND_QEMU, NULL);
    g_autoptr(ClawtGuestDesktop) desktop = clawt_guest_desktop_new("clawt");
    g_auto(GStrv) argv = NULL;
    g_autofree gchar *joined = NULL;

    clawt_vm_computer_set_ssh(CLAWT_VM_COMPUTER(computer), "root", NULL,
                              "127.0.0.1", 2222);
    clawt_vm_computer_set_desktop(CLAWT_VM_COMPUTER(computer), desktop);

    argv = clawt_vm_computer_build_desktop_argv(CLAWT_VM_COMPUTER(computer));
    g_assert_nonnull(argv);

    joined = g_strjoinv(" ", argv);

    /*
     * As the session account, not as the login commands run as.  The MCP
     * server needs the session bus of whoever is logged in at the screen,
     * and GDM will not log root in -- so root is by definition not it.
     */
    g_assert_nonnull(strstr(joined, "clawt@127.0.0.1"));
    g_assert_null(strstr(joined, "root@"));

    /*
     * -T, because this carries JSON-RPC frames rather than a session for
     * a person: a pty would translate line endings and act on control
     * characters in the middle of a message.
     */
    g_assert_nonnull(strstr(joined, " -T "));

    /* One bare word, so nothing has to survive three layers of quoting. */
    g_assert_cmpstr(argv[g_strv_length(argv) - 1], ==,
                    CLAWT_GUEST_DESKTOP_LAUNCHER);
}

typedef struct {
    GPtrArray *client;      /* what it was given */
    GPtrArray *asked;       /* the ids that are with the server */
} Judged;

static gboolean
judged_asked(const gchar *id, gpointer user_data)
{
    Judged *self = user_data;
    guint i;

    for (i = 0; i < self->asked->len; i++)
        if (g_str_equal(g_ptr_array_index(self->asked, i), id)) {
            g_ptr_array_remove_index(self->asked, i);
            return TRUE;
        }

    return FALSE;
}

static void
judged_take(const gchar *to_client, const gchar *to_server, gpointer user_data)
{
    Judged *self = user_data;

    g_assert_null(to_server);

    if (to_client != NULL)
        g_ptr_array_add(self->client, g_strdup(to_client));
}

/*
 * A server may put several messages in one, and what is decided about a
 * message is decided about each: a tool list among them is cut to what the
 * agent may use, a long result to its budget, and an answer to something
 * nobody asked goes nowhere, in a batch or alone.
 */
static void
test_a_batch_is_judged_by_its_members(void)
{
    g_auto(GStrv) permitted = g_strsplit("look", ",", -1);
    g_autoptr(ClawtMcpResults) results = clawt_mcp_results_new("t", 4096, NULL);
    ClawtMcpRelayPolicy policy = { 0 };
    g_autofree gchar *words = g_strnfill(20000, 'w');
    g_autofree gchar *batch = g_strdup_printf(
        "[{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"tools\":["
        "{\"name\":\"look\"},{\"name\":\"wipe\"}]}},"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"content\":[{"
        "\"type\":\"text\",\"text\":\"%s\"}]}},"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{}},"
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"again\":1}},"
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\"}]", words);
    Judged got = { g_ptr_array_new_with_free_func(g_free),
                   g_ptr_array_new_with_free_func(g_free) };

    policy.filter = TRUE;
    policy.permitted = permitted;
    policy.results = results;
    g_ptr_array_add(got.asked, g_strdup("1"));
    g_ptr_array_add(got.asked, g_strdup("2"));

    clawt_mcp_relay_policy_receive(&policy, batch, FALSE, judged_asked,
                                   judged_take, &got);
    g_assert_cmpuint(got.client->len, ==, 3);
    g_assert_nonnull(strstr(g_ptr_array_index(got.client, 0), "look"));
    g_assert_null(strstr(g_ptr_array_index(got.client, 0), "wipe"));
    g_assert_cmpuint(strlen(g_ptr_array_index(got.client, 1)), <, 8192);
    g_assert_nonnull(strstr(g_ptr_array_index(got.client, 2), "progress"));

    /* alone, the same */
    clawt_mcp_relay_policy_receive(
        &policy, "{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{}}", FALSE,
        judged_asked, judged_take, &got);
    g_assert_cmpuint(got.client->len, ==, 3);

    /* what the server asks, and a refusal of what it could not read */
    clawt_mcp_relay_policy_receive(
        &policy, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"ping\"}", FALSE,
        judged_asked, judged_take, &got);
    clawt_mcp_relay_policy_receive(
        &policy, "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{}}", FALSE,
        judged_asked, judged_take, &got);
    g_assert_cmpuint(got.client->len, ==, 5);

    g_ptr_array_unref(got.client);
    g_ptr_array_unref(got.asked);
}

/* A gate that opens when the file named by @user_data is there. */
static gboolean
file_gate(const gchar *tool, JsonObject *arguments, gchar **refusal,
          gpointer user_data)
{
    const gchar *dir = user_data;
    g_autofree gchar *asked = g_build_filename(dir, "asked", NULL);
    g_autofree gchar *open = g_build_filename(dir, "open", NULL);

    (void)arguments;
    *refusal = NULL;

    if (g_strcmp0(tool, "slow") != 0)
        return TRUE;

    g_file_set_contents(asked, "1\n", 2, NULL);

    while (!g_file_test(open, G_FILE_TEST_EXISTS) &&
           !g_cancellable_is_cancelled(g_cancellable_get_current())) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(2000);
    }

    return TRUE;
}

/*
 * The relay as its own process, since it owns stdin and stdout: this
 * binary again, with a server that is one line of shell.
 */
static GSubprocess *
start_relay(const gchar *server)
{
    g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
    g_autoptr(GError) error = NULL;
    GSubprocess *relay = g_subprocess_new(
        G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE,
        &error, self, "--relay", server, NULL);

    g_assert_no_error(error);
    return relay;
}

static gboolean
kill_relay(gpointer data)
{
    g_subprocess_force_exit(G_SUBPROCESS(data));
    return G_SOURCE_REMOVE;
}

static void
on_relay_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
    GPtrArray *lines = user_data;
    gchar *line = g_data_input_stream_read_line_finish(
        G_DATA_INPUT_STREAM(source), result, NULL, NULL);

    g_ptr_array_add(lines, line);
    if (line != NULL)
        g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(source),
                                            G_PRIORITY_DEFAULT, NULL,
                                            on_relay_line, lines);
}

/*
 * Feeds the relay @input, keeps its stdin open as a CLI does, and
 * returns what it wrote until it closed its own end.  A relay that does
 * not is killed after twenty seconds, which fails the caller.
 */
static GPtrArray *
relay_until_closed(const gchar *server, const gchar *input)
{
    g_autoptr(GSubprocess) relay = start_relay(server);
    g_autoptr(GDataInputStream) out = g_data_input_stream_new(
        g_subprocess_get_stdout_pipe(relay));
    GPtrArray *lines = g_ptr_array_new_with_free_func(g_free);
    guint watchdog = g_timeout_add_seconds(20, kill_relay, relay);

    g_assert_true(g_output_stream_write_all(g_subprocess_get_stdin_pipe(relay),
                                            input, strlen(input), NULL, NULL,
                                            NULL));
    g_assert_true(g_output_stream_flush(g_subprocess_get_stdin_pipe(relay),
                                        NULL, NULL));
    g_data_input_stream_read_line_async(out, G_PRIORITY_DEFAULT, NULL,
                                        on_relay_line, lines);

    while (lines->len == 0 || g_ptr_array_index(lines, lines->len - 1) != NULL)
        g_main_context_iteration(NULL, TRUE);

    g_ptr_array_set_size(lines, (gint)lines->len - 1);
    g_assert_true(g_subprocess_wait(relay, NULL, NULL));
    g_assert_true(g_subprocess_get_if_exited(relay));
    g_source_remove(watchdog);

    return lines;
}

#define CALL(id) \
    "{\"jsonrpc\":\"2.0\",\"id\":" id ",\"method\":\"tools/call\"," \
    "\"params\":{\"name\":\"look\",\"arguments\":{}}}\n"

/*
 * A server that dies owing an answer: the call it owed is answered with
 * an error, once, and the relay goes, while the CLI's end is still open.
 * One already answered is not answered again.
 */
static void
test_a_dead_server_answers_what_it_owed(void)
{
    g_autoptr(GPtrArray) lines = relay_until_closed(
        "read a; read b; "
        "echo '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}'; exit 3",
        CALL("1") CALL("\"two\""));
    g_autoptr(JsonObject) first = NULL;
    g_autoptr(JsonObject) second = NULL;

    g_assert_cmpuint(lines->len, ==, 2);
    first = parse(g_ptr_array_index(lines, 0));
    second = parse(g_ptr_array_index(lines, 1));
    g_assert_cmpint(json_object_get_int_member(first, "id"), ==, 1);
    g_assert_true(json_object_has_member(first, "result"));
    g_assert_cmpstr(json_object_get_string_member(second, "id"), ==, "two");
    g_assert_true(json_object_has_member(second, "error"));
}

/*
 * A server that dies in the middle of its answer: the call is answered
 * with an error, and the half that was written is not passed on, since a
 * client reads each line as a message.
 */
static void
test_half_an_answer_is_not_passed_on(void)
{
    g_autoptr(GPtrArray) lines = relay_until_closed(
        "read a; printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"resu'; exit 3",
        CALL("1"));
    g_autoptr(JsonObject) only = NULL;

    g_assert_cmpuint(lines->len, ==, 1);
    only = parse(g_ptr_array_index(lines, 0));
    g_assert_cmpint(json_object_get_int_member(only, "id"), ==, 1);
    g_assert_true(json_object_has_member(only, "error"));
}

/* The CLI closing first still gets the answer the server was writing. */
static void
test_a_closing_client_still_gets_its_answer(void)
{
    g_autoptr(GSubprocess) relay = start_relay(
        "read a; while read b; do :; done; "
        "echo '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}'");
    g_autofree gchar *out = NULL;
    g_autoptr(JsonObject) answer = NULL;

    g_assert_true(g_subprocess_communicate_utf8(relay, CALL("1"), NULL, &out,
                                                NULL, NULL));
    answer = parse(out);
    g_assert_true(json_object_has_member(answer, "result"));
}

static void
on_relay_exit(GObject *source, GAsyncResult *result, gpointer user_data)
{
    gboolean *over = user_data;

    g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
    *over = TRUE;
}

/*
 * Waits for @relay to go by itself, on the loop, so that the watchdog can
 * stop one that does not.
 */
static void
wait_for_relay(GSubprocess *relay)
{
    guint watchdog = g_timeout_add_seconds(30, kill_relay, relay);
    gboolean over = FALSE;

    g_subprocess_wait_async(relay, NULL, on_relay_exit, &over);

    while (!over)
        g_main_context_iteration(NULL, TRUE);

    /* A fired one has been removed, and has failed the test already. */
    g_assert_false(g_subprocess_get_if_signaled(relay) &&
                   g_subprocess_get_term_sig(relay) == SIGKILL);
    g_source_remove(watchdog);
}

/* A directory for a server to leave its word in. */
static gchar *
make_dir(void)
{
    gchar *dir = g_dir_make_tmp("clawt-relay-XXXXXX", NULL);

    g_assert_nonnull(dir);
    return dir;
}

/* The pid a server wrote to @name in @dir, once it is there. */
static gint
read_pid(const gchar *dir, const gchar *name)
{
    g_autofree gchar *path = g_build_filename(dir, name, NULL);
    gint i;

    for (i = 0; i < 2000; i++) {
        g_autofree gchar *text = NULL;

        if (g_file_get_contents(path, &text, NULL, NULL) &&
            strchr(text, '\n') != NULL)
            return (gint)g_ascii_strtoll(text, NULL, 10);

        g_usleep(5000);
    }

    g_error("%s was never written", path);
    return 0;
}

/* Whether @pid has gone, or is only waiting to be reaped. */
static gboolean
has_gone(gint pid)
{
    g_autofree gchar *path = g_strdup_printf("/proc/%d/stat", pid);
    g_autofree gchar *text = NULL;
    const gchar *state;

    if (!g_file_get_contents(path, &text, NULL, NULL))
        return TRUE;

    state = strrchr(text, ')');
    return state != NULL && state[1] == ' ' && state[2] == 'Z';
}

/*
 * Fails when @pid is still running a moment after the relay went; stopped
 * here first, or a failing run would leave it behind.
 */
static void
assert_gone(gint pid, const gchar *what)
{
    gint i;

    for (i = 0; i < 400 && !has_gone(pid); i++)
        g_usleep(5000);

    if (!has_gone(pid)) {
        (void)kill(pid, SIGKILL);
        g_error("%s was left running", what);
    }
}

/*
 * What a server that takes no notice looks like: it ignores its stdin
 * closing, being asked to stop, or both, and so does a program it started.
 */
#define DEAF_SERVER(dir) \
    "trap '' TERM HUP; sleep 60 & echo $! > " dir "/child; " \
    "echo $$ > " dir "/server; exec sleep 60"

/*
 * The client goes, and the server does not care: it, and what it started,
 * are ended all the same.  Each held the connector's credential, and an
 * agent's CLI starts its servers again on every turn.
 */
static void
test_a_deaf_server_goes_with_its_client(void)
{
    g_autofree gchar *dir = make_dir();
    g_autofree gchar *script = g_strdup_printf(DEAF_SERVER("%s"), dir, dir);
    g_autoptr(GSubprocess) relay = start_relay(script);
    gint server = read_pid(dir, "server");
    gint child = read_pid(dir, "child");

    g_assert_false(has_gone(server));
    g_assert_true(g_output_stream_close(g_subprocess_get_stdin_pipe(relay),
                                        NULL, NULL));
    wait_for_relay(relay);

    assert_gone(server, "the server");
    assert_gone(child, "the server's child");
    g_assert_true(g_subprocess_get_if_exited(relay));
    clawt_test_remove_tree(dir);
}

/*
 * The CLI stopping its relay with a signal, which is how it ends one that
 * is slow to go: the server and what it started go too, and the relay
 * still ends as the signal says.
 */
static void
test_a_stopped_relay_takes_its_server(void)
{
    g_autofree gchar *dir = make_dir();
    g_autofree gchar *script = g_strdup_printf(DEAF_SERVER("%s"), dir, dir);
    g_autoptr(GSubprocess) relay = start_relay(script);
    gint server = read_pid(dir, "server");
    gint child = read_pid(dir, "child");

    g_subprocess_send_signal(relay, SIGTERM);
    wait_for_relay(relay);

    assert_gone(server, "the server");
    assert_gone(child, "the server's child");
    g_assert_true(g_subprocess_get_if_signaled(relay));
    g_assert_cmpint(g_subprocess_get_term_sig(relay), ==, SIGTERM);
    clawt_test_remove_tree(dir);
}

/* Fails when @pid went with the relay; ends it, and all of its session. */
static void
assert_stayed(gint pid, const gchar *what)
{
    gboolean gone = has_gone(pid);

    (void)kill(-pid, SIGKILL);

    if (!gone)
        (void)kill(pid, SIGKILL);

    if (gone)
        g_error("%s was ended", what);

    assert_gone(pid, what);
}

/* Shell for @what in a session of its own, saying its pid in @dir/@name. */
#define STRAY(how, what, dir, name) \
    how " " what " -c 'echo $$ > " dir "/" name "; sleep 60; :' " \
    "< /dev/null > /dev/null 2>&1 & "

/*
 * What the server started in a session of its own is out of the group's
 * reach.  One that still holds the credential goes with it: whether its
 * parent is still there or left it behind at once, and whether it listens.
 * Everything else stays, since other programs may be using it: what no
 * longer has the variable, what has another value in it, an ssh master
 * whatever it has, and what nobody can read, which is named.
 */
static void
test_a_stray_with_the_credential_goes(void)
{
    static const gchar *const ends[] = {
        "exec sleep 60",    /* the parent is there when the relay ends it */
        "read x",           /* and here it has gone first */
    };
    static const gchar *const stays[] = { "clean", "other", "master" };
    g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
    gsize i;

    for (i = 0; i < 2 * G_N_ELEMENTS(ends); i++) {
        gboolean by_signal = i >= G_N_ELEMENTS(ends);
        g_autofree gchar *dir = make_dir();
        g_autofree gchar *link = g_build_filename(dir, "ssh", NULL);
        g_autofree gchar *shell = g_find_program_in_path("sh");
        g_auto(GStrv) parts = NULL;
        g_autofree gchar *strays = NULL;
        g_autofree gchar *script = NULL;
        g_autofree gchar *said = NULL;
        g_autofree gchar *named = NULL;
        g_autofree gchar *environ_path = NULL;
        g_autofree gchar *readable = NULL;
        g_autoptr(GDataInputStream) err = NULL;
        g_autoptr(GError) error = NULL;
        g_autoptr(GSubprocess) relay = NULL;
        gint pids[G_N_ELEMENTS(stays)];
        gint server;
        gint meek;
        gint deaf;
        gint hidden;
        gsize one;

        g_assert_cmpint(symlink(shell, link), ==, 0);
        parts = g_strsplit(
            STRAY("setsid", "sh", "@", "meek")
            "(setsid sh -c 'trap \"\" TERM HUP; echo $$ > @/deaf; "
            "exec sleep 60' < /dev/null > /dev/null 2>&1 &); "
            STRAY("env -u FAKE_KEY setsid", "sh", "@", "clean")
            STRAY("env FAKE_KEY=another setsid", "sh", "@", "other")
            STRAY("setsid", "@/ssh", "@", "master"), "@", -1);
        strays = g_strjoinv(dir, parts);
        script = g_strdup_printf(
            "%s setsid %s --unreadable %s/hidden "
            "< /dev/null > /dev/null 2>&1 & "
            "for f in meek deaf clean other master hidden; do "
            "while ! test -s %s/$f; do sleep 0.02; done; done; "
            "echo $$ > %s/server; %s",
            strays, self, dir, dir, dir, ends[i % G_N_ELEMENTS(ends)]);

        relay = g_subprocess_new(
            G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
            G_SUBPROCESS_FLAGS_STDERR_PIPE,
            &error, self, "--credentialed-relay", script, NULL);
        g_assert_no_error(error);

        server = read_pid(dir, "server");
        meek = read_pid(dir, "meek");
        deaf = read_pid(dir, "deaf");
        hidden = read_pid(dir, "hidden");
        g_assert_false(has_gone(meek));
        g_assert_false(has_gone(deaf));

        for (one = 0; one < G_N_ELEMENTS(stays); one++)
            pids[one] = read_pid(dir, stays[one]);

        if (by_signal)
            g_subprocess_send_signal(relay, SIGTERM);
        else
            g_assert_true(g_output_stream_close(
                g_subprocess_get_stdin_pipe(relay), NULL, NULL));

        wait_for_relay(relay);

        environ_path = g_strdup_printf("/proc/%d/environ", hidden);
        named = g_strdup_printf("process %d (", hidden);

        /* Root reads it all the same, and then it has the credential. */
        if (g_file_get_contents(environ_path, &readable, NULL, NULL)) {
            (void)kill(-hidden, SIGKILL);
            g_clear_pointer(&named, g_free);
        } else if (named != NULL && geteuid() != 0) {
            assert_stayed(hidden, "the one nobody can read");
        }

        for (one = 0; one < G_N_ELEMENTS(stays); one++)
            assert_stayed(pids[one], stays[one]);

        assert_gone(server, "the server");
        assert_gone(meek, "the one with a session of its own");
        assert_gone(deaf, "the one that does not listen");

        err = g_data_input_stream_new(g_subprocess_get_stderr_pipe(relay));
        said = g_data_input_stream_read_upto(err, "", 0, NULL, NULL, NULL);

        if (named != NULL && geteuid() != 0) {
            g_assert_nonnull(said);
            g_assert_nonnull(strstr(said, named));
            g_assert_nonnull(strstr(said, "test-desktop-re"));
        }

        g_assert_true(said == NULL || strstr(said, FAKE_VALUE) == NULL);
        clawt_test_remove_tree(dir);
    }
}

/* A server that was given no credential leaves nothing that has one. */
static void
test_a_stray_without_a_credential_stays(void)
{
    g_autofree gchar *dir = make_dir();
    g_auto(GStrv) parts = g_strsplit(
        STRAY("setsid", "sh", "@", "helper")
        "while ! test -s @/helper; do sleep 0.02; done; "
        "echo $$ > @/server; exec sleep 60", "@", -1);
    g_autofree gchar *script = g_strjoinv(dir, parts);
    g_autoptr(GSubprocess) relay = start_relay(script);
    gint server = read_pid(dir, "server");
    gint helper = read_pid(dir, "helper");

    g_assert_true(g_output_stream_close(g_subprocess_get_stdin_pipe(relay),
                                        NULL, NULL));
    wait_for_relay(relay);
    assert_stayed(helper, "the helper");
    assert_gone(server, "the server");
    clawt_test_remove_tree(dir);
}

/*
 * An ssh is ended by itself: what is left in its group may be what a
 * master it put in the background goes through.
 */
static void
test_an_ssh_is_ended_alone(void)
{
    g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
    g_autofree gchar *shell = g_find_program_in_path("sh");
    g_autofree gchar *dir = make_dir();
    g_autofree gchar *link = g_build_filename(dir, "ssh", NULL);
    g_autofree gchar *script = g_strdup_printf(
        "sleep 60 < /dev/null > /dev/null 2>&1 & echo $! > %s/proxy; "
        "echo $$ > %s/server; while :; do read x || sleep 0.05; done",
        dir, dir);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) relay = NULL;
    gint server;
    gint proxy;

    g_assert_cmpint(symlink(shell, link), ==, 0);
    relay = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                             G_SUBPROCESS_FLAGS_STDOUT_PIPE, &error, self,
                             "--credentialed-relay", script, link, NULL);
    g_assert_no_error(error);
    server = read_pid(dir, "server");
    proxy = read_pid(dir, "proxy");
    g_assert_true(g_output_stream_close(g_subprocess_get_stdin_pipe(relay),
                                        NULL, NULL));
    wait_for_relay(relay);
    assert_stayed(proxy, "what the ssh had started");
    assert_gone(server, "the ssh");
    clawt_test_remove_tree(dir);
}

/*
 * A relay that was started with SIGCHLD ignored: it ends its server's group
 * and answers for the server that exited, as any other does.  The server's
 * pid stays the server's, dead and unreaped, for as long as anything of its
 * group runs; and the server does not inherit the disposition.
 */
static void
test_a_relay_that_ignores_its_children(void)
{
    g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
    g_autofree gchar *dir = make_dir();
    g_autofree gchar *word = g_build_filename(dir, "sigchld", NULL);
    g_autofree gchar *script = g_strdup_printf(
        "trap '' TERM HUP; sleep 60 < /dev/null > /dev/null 2>&1 & "
        "echo $! > %s/child; echo $$ > %s/server; read a; exit 3", dir, dir);
    g_autofree gchar *stat = NULL;
    g_autofree gchar *said = NULL;
    g_autofree gchar *text = NULL;
    g_autoptr(GDataInputStream) out = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) relay = NULL;
    g_autoptr(GSubprocess) asking = NULL;
    gboolean running = TRUE;
    gint server;
    gint child;
    gint i;

    relay = g_subprocess_new(
        G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE,
        &error, self, "--childless-relay", "sh", "-c", script, NULL);
    g_assert_no_error(error);
    server = read_pid(dir, "server");
    child = read_pid(dir, "child");
    stat = g_strdup_printf("/proc/%d/stat", server);
    g_assert_true(g_output_stream_write_all(
        g_subprocess_get_stdin_pipe(relay), CALL("1"), strlen(CALL("1")),
        NULL, NULL, NULL));

    /* Looked at in this order: a child that still runs ran then too. */
    for (i = 0; running && i < 2000; i++) {
        gboolean kept = g_file_test(stat, G_FILE_TEST_EXISTS);

        running = !has_gone(child);

        if (running && !kept) {
            (void)kill(child, SIGKILL);
            g_error("the server was reaped before its group had gone");
        }

        g_usleep(2000);
    }

    wait_for_relay(relay);
    assert_gone(child, "the server's child");
    assert_gone(server, "the server");
    g_assert_true(g_subprocess_get_if_exited(relay));

    out = g_data_input_stream_new(g_subprocess_get_stdout_pipe(relay));
    said = g_data_input_stream_read_line(out, NULL, NULL, NULL);
    g_assert_nonnull(said);
    g_assert_nonnull(strstr(said, "\"id\":1"));
    g_assert_nonnull(strstr(said, "error"));

    asking = g_subprocess_new(
        G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE,
        &error, self, "--childless-relay", self, "--says-sigchld", word, NULL);
    g_assert_no_error(error);
    wait_for_relay(asking);
    g_assert_true(g_file_get_contents(word, &text, NULL, NULL));
    g_assert_cmpstr(text, ==, "default");
    clawt_test_remove_tree(dir);
}

/*
 * A server that writes down what it hears and says nothing.  Its stdout is
 * kept open: one that closes it has gone, and is ended before it has read.
 */
#define LISTENER "exec 3>&1; exec tee %s > /dev/null"

#define GATED_CALL(id, tool) \
    "{\"jsonrpc\":\"2.0\",\"id\":" id ",\"method\":\"tools/call\"," \
    "\"params\":{\"name\":\"" tool "\",\"arguments\":{}}}\n"

/*
 * A call with a person when it is withdrawn, or when the client goes, is
 * not made however they decide; nor does the server hear of a cancellation
 * of what it never saw.
 */
static void
test_a_call_left_at_the_gate_is_not_made(void)
{
    gint gone;

    for (gone = 0; gone < 2; gone++) {
        g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
        g_autofree gchar *dir = make_dir();
        g_autofree gchar *heard = g_build_filename(dir, "heard", NULL);
        g_autofree gchar *open = g_build_filename(dir, "open", NULL);
        g_autofree gchar *script = g_strdup_printf(LISTENER, heard);
        g_autofree gchar *text = NULL;
        g_autoptr(GError) error = NULL;
        g_autoptr(GSubprocess) relay = g_subprocess_new(
            G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE,
            &error, self, "--gated-relay", script, dir, NULL);
        GOutputStream *say;

        g_assert_no_error(error);
        say = g_subprocess_get_stdin_pipe(relay);
        g_assert_true(g_output_stream_write_all(
            say, GATED_CALL("5", "slow") GATED_CALL("6", "queued"),
            strlen(GATED_CALL("5", "slow") GATED_CALL("6", "queued")), NULL,
            NULL, NULL));
        (void)read_pid(dir, "asked");

        if (gone == 0) {
            static const gchar cancel[] =
                "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\","
                "\"params\":{\"requestId\":5}}\n"
                "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\","
                "\"params\":{\"requestId\":6}}\n" GATED_CALL("7", "after");

            g_assert_true(g_output_stream_write_all(
                say, cancel, sizeof(cancel) - 1, NULL, NULL, NULL));
            g_usleep(300 * G_TIME_SPAN_MILLISECOND);
            g_assert_true(g_file_set_contents(open, "1", 1, NULL));
        }

        g_assert_true(g_output_stream_close(say, NULL, NULL));

        if (gone == 1) {
            g_usleep(3600 * G_TIME_SPAN_MILLISECOND);
            g_assert_true(g_file_set_contents(open, "1", 1, NULL));
        }

        wait_for_relay(relay);
        g_assert_true(g_file_get_contents(heard, &text, NULL, NULL));
        g_assert_null(strstr(text, "slow"));
        g_assert_null(strstr(text, "queued"));
        g_assert_null(strstr(text, "cancelled"));
        g_assert_true((strstr(text, "after") != NULL) == (gone == 0));
        clawt_test_remove_tree(dir);
    }
}

/*
 * A server that behaves is not hurried: it sees its stdin close, and what
 * it does on the way out is done.  Asked by a signal, the same.
 */
static void
test_a_good_server_finishes(void)
{
    static const gchar *const scripts[] = {
        "echo $$ > %s/server; while read a; do :; done; sleep 0.3; "
        "echo bye > %s/said",
        "trap 'sleep 0.3; echo bye > %s/said; exit 0' TERM; "
        "echo $$ > %s/server; while :; do sleep 0.05; done"
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(scripts); i++) {
        g_autofree gchar *dir = make_dir();
        g_autofree gchar *said = g_build_filename(dir, "said", NULL);
        g_auto(GStrv) parts = g_strsplit(scripts[i], "%s", -1);
        g_autofree gchar *script = g_strjoinv(dir, parts);
        g_autoptr(GSubprocess) relay = start_relay(script);

        (void)read_pid(dir, "server");

        if (i == 0)
            g_assert_true(g_output_stream_close(
                g_subprocess_get_stdin_pipe(relay), NULL, NULL));
        else
            g_subprocess_send_signal(relay, SIGTERM);

        wait_for_relay(relay);
        g_assert_true(g_file_test(said, G_FILE_TEST_EXISTS));
        clawt_test_remove_tree(dir);
    }
}

/*
 * Nobody decides at all: the relay stops waiting for them, answers what it
 * was asked, and ends.  A yes would have run nothing by then.
 */
static void
test_an_approval_is_not_waited_for_ever(void)
{
    g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
    g_autofree gchar *dir = make_dir();
    g_autofree gchar *heard = g_build_filename(dir, "heard", NULL);
    g_autofree gchar *script = g_strdup_printf(LISTENER, heard);
    g_autofree gchar *text = NULL;
    g_autofree gchar *said = NULL;
    g_autoptr(GDataInputStream) out = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) relay = g_subprocess_new(
        G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE,
        &error, self, "--impatient-relay", script, dir, NULL);
    GOutputStream *say;

    g_assert_no_error(error);
    say = g_subprocess_get_stdin_pipe(relay);
    g_assert_true(g_output_stream_write_all(
        say, GATED_CALL("5", "slow"), strlen(GATED_CALL("5", "slow")), NULL,
        NULL, NULL));
    (void)read_pid(dir, "asked");
    g_assert_true(g_output_stream_close(say, NULL, NULL));
    wait_for_relay(relay);

    out = g_data_input_stream_new(g_subprocess_get_stdout_pipe(relay));
    said = g_data_input_stream_read_line(out, NULL, NULL, NULL);
    g_assert_nonnull(said);
    g_assert_nonnull(strstr(said, "\"id\":5"));
    g_assert_nonnull(strstr(said, "error"));
    g_assert_true(g_file_get_contents(heard, &text, NULL, NULL));
    g_assert_cmpstr(text, ==, "");
    clawt_test_remove_tree(dir);
}

/* A process nobody can read the environment of, until it is killed. */
static int
be_unreadable(const gchar *file)
{
    g_autofree gchar *pid = g_strdup_printf("%d\n", (gint)getpid());

#if defined(__linux__)
    (void)prctl(PR_SET_DUMPABLE, 0);
#endif
    if (!g_file_set_contents(file, pid, -1, NULL))
        return 1;

    sleep(60);
    return 0;
}

int
main(int argc, char *argv[])
{
    if (argc == 3 && g_strcmp0(argv[1], "--unreadable") == 0)
        return be_unreadable(argv[2]);

    if (argc == 3 && g_strcmp0(argv[1], "--says-sigchld") == 0)
        return g_file_set_contents(argv[2],
                                   signal(SIGCHLD, SIG_DFL) == SIG_IGN
                                       ? "ignored" : "default", -1, NULL)
            ? 0 : 1;

    if (argc > 3 && g_strcmp0(argv[1], "--childless-relay") == 0) {
        (void)signal(SIGCHLD, SIG_IGN);
        return clawt_mcp_relay_run_unfiltered(argv + 2, NULL);
    }

    if (argc >= 3 && g_strcmp0(argv[1], "--credentialed-relay") == 0) {
        gchar *server[] = { argc > 3 ? argv[3] : (gchar *)"sh",
                            (gchar *)"-c", argv[2], NULL };
        gchar *envp[] = { (gchar *)"FAKE_HOST=example",
                          (gchar *)"FAKE_KEY=" FAKE_VALUE, NULL };
        ClawtMcpRelayPolicy policy = { 0 };

        policy.credential = "FAKE_KEY";
        return clawt_mcp_relay_run_policy(server, envp, &policy);
    }

    if (argc == 4 && g_strcmp0(argv[1], "--impatient-relay") == 0) {
        gchar *server[] = { (gchar *)"sh", (gchar *)"-c", argv[2], NULL };
        ClawtMcpRelayPolicy policy = { 0 };

        policy.gate = file_gate;
        policy.gate_data = argv[3];
        policy.gone_timeout_ms = 300;
        return clawt_mcp_relay_run_policy(server, NULL, &policy);
    }

    if (argc == 3 && g_strcmp0(argv[1], "--relay") == 0) {
        gchar *server[] = { (gchar *)"sh", (gchar *)"-c", argv[2], NULL };

        return clawt_mcp_relay_run_unfiltered(server, NULL);
    }

    if (argc == 4 && g_strcmp0(argv[1], "--gated-relay") == 0) {
        gchar *server[] = { (gchar *)"sh", (gchar *)"-c", argv[2], NULL };

        return clawt_mcp_relay_run_unfiltered_gated(server, NULL, file_gate,
                                                    argv[3]);
    }

    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/desktop-relay/a-dead-server-answers-what-it-owed",
                    test_a_dead_server_answers_what_it_owed);
    g_test_add_func("/desktop-relay/half-an-answer-is-not-passed-on",
                    test_half_an_answer_is_not_passed_on);
    g_test_add_func("/desktop-relay/a-closing-client-still-gets-its-answer",
                    test_a_closing_client_still_gets_its_answer);
    g_test_add_func("/desktop-relay/a-deaf-server-goes-with-its-client",
                    test_a_deaf_server_goes_with_its_client);
    g_test_add_func("/desktop-relay/a-stopped-relay-takes-its-server",
                    test_a_stopped_relay_takes_its_server);
    g_test_add_func("/desktop-relay/a-batch-is-judged-by-its-members",
                    test_a_batch_is_judged_by_its_members);
    g_test_add_func("/desktop-relay/a-call-left-at-the-gate-is-not-made",
                    test_a_call_left_at_the_gate_is_not_made);
    g_test_add_func("/desktop-relay/a-stray-with-the-credential-goes",
                    test_a_stray_with_the_credential_goes);
    g_test_add_func("/desktop-relay/a-relay-that-ignores-its-children",
                    test_a_relay_that_ignores_its_children);
    g_test_add_func("/desktop-relay/an-ssh-is-ended-alone",
                    test_an_ssh_is_ended_alone);
    g_test_add_func("/desktop-relay/a-stray-without-a-credential-stays",
                    test_a_stray_without_a_credential_stays);
    g_test_add_func("/desktop-relay/an-approval-is-not-waited-for-ever",
                    test_an_approval_is_not_waited_for_ever);
    g_test_add_func("/desktop-relay/a-good-server-finishes",
                    test_a_good_server_finishes);

    g_test_add_func("/desktop-relay/outbound/permitted",
                    test_a_permitted_call_goes_through);
    g_test_add_func("/desktop-relay/outbound/refused",
                    test_a_refused_call_is_not_forwarded);
    g_test_add_func("/desktop-relay/outbound/refused-notification",
                    test_a_refused_notification_is_dropped_silently);
    g_test_add_func("/desktop-relay/outbound/other-methods",
                    test_other_methods_pass_untouched);
    g_test_add_func("/desktop-relay/outbound/policy-unparseable",
                    test_policy_refuses_unparseable_lines);
    g_test_add_func("/desktop-relay/outbound/unparseable",
                    test_unparseable_input_is_refused);
    g_test_add_func("/desktop-relay/outbound/cr-in-valid-object",
                    test_a_cr_inside_a_valid_object_is_refused);
    g_test_add_func("/desktop-relay/outbound/batch", test_a_batch_is_refused);
    g_test_add_func("/desktop-relay/outbound/fails-closed",
                    test_no_permitted_tools_refuses_everything);
    g_test_add_func("/desktop-relay/inbound/tools-list-filtered",
                    test_tools_list_loses_the_refused_ones);
    g_test_add_func("/desktop-relay/inbound/untouched-is-verbatim",
                    test_an_untouched_result_is_not_rewritten);
    g_test_add_func("/desktop-relay/inbound/other-results",
                    test_a_reply_that_is_not_a_tool_list_is_untouched);
    g_test_add_func("/desktop-relay/argv/none-without-a-desktop",
                    test_no_desktop_means_no_command);
    g_test_add_func("/desktop-relay/argv/session-account",
                    test_the_command_reaches_the_session_account);

    return g_test_run();
}
