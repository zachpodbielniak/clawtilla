/*
 * test-list-arguments.c - A list, however an agent spells it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A tool's list is text, separated by commas or lines, and a model as
 * often sends a JSON array.  It was read as no argument at all, so a
 * delegation told to wait for a task started at once (VENTURE #1019).
 * Each of these sends an array where text is declared, or the other way
 * round, and looks at what the tool did rather than at what it said.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-util.h"

#include "core/clawt-daemon-private.h"

typedef struct {
    gchar        *dir;
    ClawtDaemon  *daemon;
    GMainContext *context;
} Fixture;

static void
fixture_setup(Fixture *fixture)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;

    fixture->dir = g_dir_make_tmp("clawt-lists-XXXXXX", NULL);
    path = g_build_filename(fixture->dir, "config.yaml", NULL);
    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "agents:\n"
        "  - id: chief\n    chief_of_staff: true\n"
        "    tools:\n      schedule: true\n"
        "  - id: beta\n"
        "  - id: gamma\n",
        fixture->dir, fixture->dir, fixture->dir, fixture->dir);
    g_assert_true(g_file_set_contents(path, yaml, -1, &error));

    fixture->context = g_main_context_new();
    fixture->daemon = clawt_daemon_new(path, fixture->context);
    g_assert_true(clawt_daemon_start(fixture->daemon, &error));
    g_assert_no_error(error);
}

static void
fixture_teardown(Fixture *fixture)
{
    clawt_daemon_stop(fixture->daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&fixture->daemon);
    while (g_main_context_iteration(fixture->context, FALSE))
        ;
    g_clear_pointer(&fixture->context, g_main_context_unref);
    clawt_test_remove_tree(fixture->dir);
    g_clear_pointer(&fixture->dir, g_free);
}

static JsonNode *
request_for(const gchar *tool, const gchar *arguments)
{
    g_autofree gchar *text = g_strdup_printf(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, arguments);
    g_autoptr(GError) error = NULL;
    JsonNode *request = json_from_string(text, &error);

    g_assert_no_error(error);
    return request;
}

/* The answer's text, and whether it is an error. */
static gchar *
answer_text(JsonNode *response, gboolean *is_error)
{
    JsonObject *result = json_object_get_object_member(
        json_node_get_object(response), "result");

    *is_error = json_object_get_boolean_member(result, "isError");
    return g_strdup(json_object_get_string_member(
        json_array_get_object_element(
            json_object_get_array_member(result, "content"), 0), "text"));
}

static gchar *
call(Fixture *fixture, const gchar *tool, const gchar *arguments,
     gboolean *is_error)
{
    g_autoptr(JsonNode) request = request_for(tool, arguments);
    g_autoptr(JsonNode) response = clawt_mcp_tools_call(
        clawt_daemon_get_mcp_tools(fixture->daemon), "chief", NULL, request);
    gchar *text = answer_text(response, is_error);

    g_test_message("%s %s: %s", tool, arguments, text);
    return text;
}

static void
test_after_as_an_array(void)
{
    static const gchar *const unread[] = {
        "[7]", "[[\"x\"]]", "{\"id\":\"x\"}", "true", "[\"a,b\"]"
    };
    Fixture fixture = { 0 };
    ClawtTaskManager *tasks;
    ClawtTask *first;
    g_autoptr(GPtrArray) made = NULL;
    g_autoptr(GPtrArray) blockers = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *arguments = NULL;
    g_autofree gchar *said = NULL;
    gboolean is_error = TRUE;
    guint i;

    fixture_setup(&fixture);
    tasks = clawt_daemon_get_tasks(fixture.daemon);
    first = clawt_task_manager_create(tasks, "chief", "gamma", "build it",
                                      NULL, &error);
    g_assert_no_error(error);

    arguments = g_strdup_printf(
        "{\"agent_id\":\"beta\",\"task\":\"ship it\",\"after\":[\"%s\"]}",
        clawt_task_get_id(first));
    said = call(&fixture, "clawtilla_delegate", arguments, &is_error);
    g_assert_false(is_error);

    made = clawt_task_manager_list(tasks, "beta", FALSE);
    g_assert_cmpuint(made->len, ==, 1);
    g_assert_cmpint(clawt_task_get_state(g_ptr_array_index(made, 0)), ==,
                    CLAWT_TASK_BLOCKED);
    blockers = clawt_task_manager_blockers(
        tasks, clawt_task_get_id(g_ptr_array_index(made, 0)));
    g_assert_cmpuint(blockers->len, ==, 1);

    /* What cannot be read is refused by name, before any work is made. */
    for (i = 0; i < G_N_ELEMENTS(unread); i++) {
        g_autofree gchar *bad = g_strdup_printf(
            "{\"agent_id\":\"gamma\",\"task\":\"ship it\",\"after\":%s}",
            unread[i]);
        g_autofree gchar *why = call(&fixture, "clawtilla_delegate", bad,
                                     &is_error);
        g_autoptr(GPtrArray) theirs = clawt_task_manager_list(tasks, "gamma",
                                                              FALSE);

        g_assert_true(is_error);
        g_assert_nonnull(strstr(why, "after"));
        g_assert_cmpuint(theirs->len, ==, 1);
    }

    fixture_teardown(&fixture);
}

/* The other lists, by what came of them. */
static void
test_the_other_lists(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GPtrArray) open = NULL;
    ClawtRoom *room;
    const gchar *const *options;
    g_autofree gchar *made = NULL;
    g_autofree gchar *asked = NULL;
    g_autofree gchar *attached = NULL;
    gboolean is_error = TRUE;

    fixture_setup(&fixture);

    made = call(&fixture, "clawtilla_create_room",
                "{\"room_id\":\"launch\","
                "\"members\":[\"chief\",\"beta\",\"gamma\"]}", &is_error);
    g_assert_false(is_error);
    room = clawt_room_manager_get(fixture.daemon->rooms, "launch");
    g_assert_nonnull(room);
    g_assert_true(clawt_room_has_member(room, "beta"));
    g_assert_true(clawt_room_has_member(room, "gamma"));

    /* A choice may hold a comma: these are one a line. */
    asked = call(&fixture, "clawtilla_ask_decision",
                 "{\"question\":\"Which?\",\"default\":\"blue\","
                 "\"options\":[\"red, mostly\",\"blue\"]}", &is_error);
    g_assert_false(is_error);
    open = clawt_decision_store_list(fixture.daemon->decisions, TRUE);
    g_assert_cmpuint(open->len, ==, 1);
    options = clawt_decision_get_options(g_ptr_array_index(open, 0));
    g_assert_cmpstr(options[0], ==, "red, mostly");
    g_assert_cmpstr(options[1], ==, "blue");

    /* And the other way round: one file, not in an array, is not dropped. */
    attached = call(&fixture, "clawtilla_message_user",
                    "{\"body\":\"the report\","
                    "\"attachments\":\"/nonexistent/report.pdf\"}",
                    &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(attached, "report.pdf"));

    fixture_teardown(&fixture);
}

/* A person's room, and how many messages are in it. */
static guint
told_the_operator(Fixture *fixture)
{
    ClawtRoom *room = clawt_room_manager_get_direct(fixture->daemon->rooms,
                                                    "chief", "user");

    return (room != NULL) ? clawt_room_get_message_count(room) : 0;
}

/*
 * An optional argument nobody meant to use, as models write one, is no
 * argument: "" and "[]" were each one file of that name, and the message
 * they came with was not sent.
 */
static void
test_an_empty_array_is_none(void)
{
    static const gchar *const empty[] = {
        "\"\"", "\"  \"", "\"[]\"", "\" [ ] \"", "[]", "null"
    };
    Fixture fixture = { 0 };
    ClawtTaskManager *tasks;
    ClawtTask *first;
    g_autoptr(GPtrArray) made = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *arguments = NULL;
    g_autofree gchar *said = NULL;
    g_autofree gchar *named = NULL;
    gboolean is_error = TRUE;
    guint i;

    fixture_setup(&fixture);
    for (i = 0; i < G_N_ELEMENTS(empty); i++) {
        g_autofree gchar *asked = g_strdup_printf(
            "{\"body\":\"hello %u\",\"attachments\":%s}", i, empty[i]);
        g_autofree gchar *reply = call(&fixture, "clawtilla_message_user",
                                       asked, &is_error);

        g_assert_false(is_error);
        g_assert_cmpuint(told_the_operator(&fixture), ==, i + 1);
    }

    /* An array written as text is that array, not one file called it. */
    named = call(&fixture, "clawtilla_message_user",
                 "{\"body\":\"x\",\"attachments\":"
                 "\"[\\\"/nonexistent/a.pdf\\\"]\"}", &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(named, "/nonexistent/a.pdf"));
    g_assert_null(strstr(named, "[\""));

    /* And so is a list. */
    tasks = clawt_daemon_get_tasks(fixture.daemon);
    first = clawt_task_manager_create(tasks, "chief", "gamma", "build it",
                                      NULL, &error);
    g_assert_no_error(error);
    arguments = g_strdup_printf(
        "{\"agent_id\":\"beta\",\"task\":\"ship it\","
        "\"after\":\"[\\\"%s\\\"]\"}", clawt_task_get_id(first));
    said = call(&fixture, "clawtilla_delegate", arguments, &is_error);
    g_assert_false(is_error);
    made = clawt_task_manager_list(tasks, "beta", FALSE);
    g_assert_cmpuint(made->len, ==, 1);
    g_assert_cmpint(clawt_task_get_state(g_ptr_array_index(made, 0)), ==,
                    CLAWT_TASK_BLOCKED);

    fixture_teardown(&fixture);
}

static ClawtRoutine *
routine_called(Fixture *fixture, const gchar *id)
{
    return clawt_config_get_routine(clawt_daemon_get_config(fixture->daemon),
                                    id);
}

/* That the report is still what it was written as. */
static void
assert_the_report(Fixture *fixture)
{
    ClawtRoutine *routine = routine_called(fixture, "rep");

    g_assert_nonnull(routine);
    g_assert_cmpstr(clawt_routine_get_string(routine, "instructions"), ==,
                    "Write the report");
    g_assert_cmpstr(clawt_routine_get_string(routine, "at"), ==, "16:30");
    g_assert_cmpstr(clawt_routine_get_string(routine, "weekday"), ==,
                    "friday");
}

/*
 * A null is an argument that was not given.  An update that changed the
 * jitter and sent null for the rest erased the brief and moved Friday to
 * Monday; a field of the wrong type did the same (VENTURE #1023).
 */
static void
test_null_is_not_given(void)
{
    static const gchar *const wrong[] = {
        "\"at\":17", "\"weekday\":5", "\"instructions\":[\"x\"]",
        "\"instructions\":\"\"", "\"instructions\":\"  \"",
        "\"model\":true"
    };
    Fixture fixture = { 0 };
    g_autoptr(GPtrArray) made = NULL;
    g_autofree gchar *added = NULL;
    g_autofree gchar *changed = NULL;
    g_autofree gchar *nothing = NULL;
    g_autofree gchar *delegated = NULL;
    g_autofree gchar *missing = NULL;
    gboolean is_error = TRUE;
    guint i;

    fixture_setup(&fixture);
    added = call(&fixture, "clawtilla_routine_add",
                 "{\"id\":\"rep\",\"instructions\":\"Write the report\","
                 "\"schedule\":\"weekly\",\"weekday\":\"friday\","
                 "\"at\":\"16:30\",\"cron\":null,\"when\":null,"
                 "\"kind\":null}", &is_error);
    g_assert_false(is_error);
    assert_the_report(&fixture);

    changed = call(&fixture, "clawtilla_routine_update",
                   "{\"id\":\"rep\",\"jitter_seconds\":60,"
                   "\"instructions\":null,\"at\":null,\"weekday\":null,"
                   "\"schedule\":null,\"kind\":null,\"when\":null,"
                   "\"enabled\":null}", &is_error);
    g_assert_false(is_error);
    assert_the_report(&fixture);
    g_assert_cmpint(clawt_routine_get_int(routine_called(&fixture, "rep"),
                                          "jitter_seconds"), ==, 60);

    nothing = call(&fixture, "clawtilla_routine_update",
                   "{\"id\":\"rep\",\"instructions\":null}", &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(nothing, "Nothing to change"));

    for (i = 0; i < G_N_ELEMENTS(wrong); i++) {
        g_autofree gchar *asked = g_strdup_printf(
            "{\"id\":\"rep\",\"jitter_seconds\":90,%s}", wrong[i]);
        g_autofree gchar *why = call(&fixture, "clawtilla_routine_update",
                                     asked, &is_error);

        g_assert_true(is_error);
        g_assert_true(strstr(why, "must be text") != NULL ||
                      strstr(why, "cannot be empty") != NULL);
        assert_the_report(&fixture);
        g_assert_cmpint(clawt_routine_get_int(
                            routine_called(&fixture, "rep"),
                            "jitter_seconds"), ==, 60);
    }

    /* An add that is refused leaves no routine behind. */
    missing = call(&fixture, "clawtilla_routine_add",
                   "{\"id\":\"other\",\"instructions\":\"x\",\"at\":17}",
                   &is_error);
    g_assert_true(is_error);
    g_assert_null(routine_called(&fixture, "other"));

    /* Every tool, not only these: a delegation with its options null. */
    delegated = call(&fixture, "clawtilla_delegate",
                     "{\"agent_id\":\"beta\",\"task\":\"ship it\","
                     "\"after\":null,\"parent\":null,\"model\":null,"
                     "\"repo\":null,\"project\":null}", &is_error);
    g_assert_false(is_error);
    made = clawt_task_manager_list(clawt_daemon_get_tasks(fixture.daemon),
                                   "beta", FALSE);
    g_assert_cmpuint(made->len, ==, 1);

    fixture_teardown(&fixture);
}

static void
on_called(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source;
    *(JsonNode **)data = g_task_propagate_pointer(G_TASK(result), NULL);
}

/* The route that answers later refuses the same way. */
static void
test_the_deferred_route(void)
{
    Fixture fixture = { 0 };
    g_autoptr(JsonNode) request = request_for("clawtilla_delegate",
        "{\"agent_id\":\"beta\",\"task\":\"ship it\",\"after\":[7],"
        "\"repo\":\"/nonexistent\"}");
    g_autoptr(JsonNode) response = NULL;
    g_autoptr(GPtrArray) made = NULL;
    g_autofree gchar *why = NULL;
    ClawtMcpTools *tools;
    gboolean is_error = FALSE;

    fixture_setup(&fixture);
    tools = clawt_daemon_get_mcp_tools(fixture.daemon);
    g_assert_true(clawt_mcp_tools_call_defers(tools, "chief", request));
    clawt_mcp_tools_call_async(tools, "chief", NULL, request, on_called,
                               &response);
    while (response == NULL)
        g_main_context_iteration(fixture.context, TRUE);

    why = answer_text(response, &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(why, "after could not be read"));
    made = clawt_task_manager_list(clawt_daemon_get_tasks(fixture.daemon),
                                   "beta", FALSE);
    g_assert_cmpuint(made->len, ==, 0);

    fixture_teardown(&fixture);
}

/* What a list is here is not JSON Schema's to know. */
static void
test_the_schema_names_json_types(void)
{
    static const gchar *const types[] = {
        "string", "integer", "boolean", "number", "object", "array", NULL
    };
    Fixture fixture = { 0 };
    g_autoptr(JsonNode) listing = NULL;
    JsonArray *tools;
    guint lists = 0;
    guint i;

    fixture_setup(&fixture);
    listing = clawt_mcp_tools_list(clawt_daemon_get_mcp_tools(fixture.daemon),
                                   "chief");
    tools = json_object_get_array_member(json_node_get_object(listing),
                                         "tools");

    for (i = 0; i < json_array_get_length(tools); i++) {
        JsonObject *tool = json_array_get_object_element(tools, i);
        JsonObject *properties = json_object_get_object_member(
            json_object_get_object_member(tool, "inputSchema"), "properties");
        g_autoptr(GList) names = json_object_get_members(properties);
        GList *link;

        for (link = names; link != NULL; link = link->next) {
            const gchar *type = json_object_get_string_member(
                json_object_get_object_member(properties, link->data),
                "type");

            g_assert_true(g_strv_contains(types, type));
            if (g_strcmp0(link->data, "after") == 0) {
                g_assert_cmpstr(type, ==, "string");
                lists++;
            }
        }
    }
    g_assert_cmpuint(lists, ==, 2);

    fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/list-arguments/after", test_after_as_an_array);
    g_test_add_func("/list-arguments/others", test_the_other_lists);
    g_test_add_func("/list-arguments/empty", test_an_empty_array_is_none);
    g_test_add_func("/list-arguments/null", test_null_is_not_given);
    g_test_add_func("/list-arguments/deferred", test_the_deferred_route);
    g_test_add_func("/list-arguments/schema",
                    test_the_schema_names_json_types);

    return g_test_run();
}
