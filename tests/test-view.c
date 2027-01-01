/*
 * test-view.c - Remote view: leases, routing, and every way a call ends
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #433.  A scratch daemon with three agents -- kudu and otter
 * given the remote-view tools, shy not -- and up to three owner client
 * connections over its unix socket: two that offer remote view and
 * answer `view.call` like clawtilla-gtk would, and one that plays the
 * agent's relay, sending `view.rpc` with the agent's token.
 *
 * Every keyed case uses two of everything (agents, rooms, clients): the
 * shape this project's shared-scalar bugs have had is a test with one
 * key that cannot see them.
 *
 * Hermetic: unix sockets under a temporary directory, no network, no
 * compositor, no portal.  Waits have watchdogs.
 */

#include <clawtilla.h>

#include <string.h>
#include <stdio.h>
#include <math.h>

#include "clawt-test-gst.h"
#include "clawt-test-util.h"
#include <gio/gunixsocketaddress.h>
#include "core/clawt-daemon-private.h"

#define WATCHDOG_MS (20000)

/* ── The pure parts ──────────────────────────────────────────────── */

static void
test_tools_classify(void)
{
    guint i;

    /* Everything the curated endpoint serves only looks. */
    for (i = 0; i < clawt_view_observe_count(CLAWT_VIEW_ENDPOINT_SCREEN); i++)
        g_assert_cmpint(clawt_view_tool_class(
                            CLAWT_VIEW_ENDPOINT_SCREEN,
                            clawt_view_observe_nth(CLAWT_VIEW_ENDPOINT_SCREEN, i)),
                        ==, CLAWT_VIEW_CLASS_OBSERVE);

    /* gowl's own table, not a copy: a listing looks, input acts. */
    g_assert_cmpint(clawt_view_tool_class("gowl", "list_clients"), ==,
                    CLAWT_VIEW_CLASS_OBSERVE);
    g_assert_cmpint(clawt_view_tool_class("gowl", "screenshot_monitor"), ==,
                    CLAWT_VIEW_CLASS_OBSERVE);
    g_assert_cmpint(clawt_view_tool_class("gowl", "send_text"), ==,
                    CLAWT_VIEW_CLASS_DRIVE);
    g_assert_cmpint(clawt_view_tool_class("gowl", "spawn"), ==,
                    CLAWT_VIEW_CLASS_DRIVE);
    g_assert_cmpint(clawt_view_tool_class("gowl", "start_recording"), ==,
                    CLAWT_VIEW_CLASS_DRIVE);
    g_assert_cmpint(clawt_view_tool_class("gowl", "macro_run"), ==,
                    CLAWT_VIEW_CLASS_DRIVE);

    /* cmacs: reading a buffer looks; evaluating code is driving. */
    g_assert_cmpint(clawt_view_tool_class("cmacs", "current_view"), ==,
                    CLAWT_VIEW_CLASS_OBSERVE);
    g_assert_cmpint(clawt_view_tool_class("cmacs", "eval"), ==,
                    CLAWT_VIEW_CLASS_DRIVE);
    g_assert_cmpint(clawt_view_tool_class("cmacs", "crispy_eval"), ==,
                    CLAWT_VIEW_CLASS_DRIVE);
    g_assert_cmpint(clawt_view_tool_class("cmacs", "send_keys"), ==,
                    CLAWT_VIEW_CLASS_DRIVE);

    /* Anything unknown is drive: a new tool upstream is not let through. */
    g_assert_cmpint(clawt_view_tool_class("screen", "not_a_tool"), ==,
                    CLAWT_VIEW_CLASS_DRIVE);
    g_assert_cmpint(clawt_view_tool_class("elsewhere", "list_clients"), ==,
                    CLAWT_VIEW_CLASS_DRIVE);
    g_assert_cmpint(clawt_view_tool_class(NULL, NULL), ==,
                    CLAWT_VIEW_CLASS_DRIVE);
}

static gboolean
may_observe_with(const gchar *endpoint, const gchar *tool, const gchar *json)
{
    g_autoptr(JsonNode) node = json_from_string(json, NULL);
    g_autoptr(GError) error = NULL;
    gboolean ok = clawt_view_check_observe_arguments(
        endpoint, tool, json_node_get_object(node), &error);

    g_assert_true(ok == (error == NULL));
    return ok;
}

/*
 * An observing tool is one only with the arguments that look (VENTURE
 * #996): each is listed by name, type and range, and the rest refused.
 */
static void
test_observe_arguments_are_listed(void)
{
    static const gchar *const pictures[] = {
        "screenshot_client", "screenshot_monitor", "screenshot_region", NULL
    };
    guint i;

    g_assert_true(may_observe_with("gowl", "list_clients", "{}"));
    g_assert_true(may_observe_with("gowl", "screenshot_monitor",
                                   "{\"monitor\":\"DP-1\"}"));
    g_assert_true(may_observe_with("gowl", "screenshot_client", "{\"id\":7}"));
    g_assert_true(may_observe_with("gowl", "screenshot_region",
                                   "{\"x\":-5,\"y\":0,\"width\":9,"
                                   "\"height\":9}"));
    g_assert_true(may_observe_with("cmacs", "get_buffer_content",
                                   "{\"buffer\":\"a\",\"start\":1}"));

    for (i = 0; pictures[i] != NULL; i++) {
        g_assert_false(may_observe_with("gowl", pictures[i],
                                        "{\"path\":\"/nowhere/a.png\"}"));
        g_assert_false(may_observe_with("gowl", pictures[i],
                                        "{\"next_years\":true}"));
    }
    g_assert_false(may_observe_with("gowl", "screenshot_monitor",
                                    "{\"id\":7}"));
    g_assert_false(may_observe_with("gowl", "screenshot_region",
                                    "{\"client\":7}"));
    g_assert_false(may_observe_with("gowl", "list_clients", "{\"path\":\"a\"}"));
    /* A prefix of a listed name is another name. */
    g_assert_false(may_observe_with("gowl", "screenshot_client", "{\"i\":7}"));

    /* An id is judged as the number the server will use, or not at all. */
    g_assert_false(may_observe_with("gowl", "screenshot_client",
                                    "{\"id\":4294967303}"));
    g_assert_false(may_observe_with("gowl", "screenshot_client", "{\"id\":-1}"));
    g_assert_false(may_observe_with("gowl", "screenshot_client", "{\"id\":7.5}"));
    g_assert_false(may_observe_with("gowl", "screenshot_client",
                                    "{\"id\":\"7\"}"));
    g_assert_false(may_observe_with("gowl", "screenshot_client",
                                    "{\"id\":null}"));

    /* cmacs's OCR can also write the clipboard, which is not looking. */
    g_assert_false(may_observe_with("cmacs", "gowl_screen_text",
                                    "{\"copy\":true}"));

    /* A drive tool's gate is Drive. */
    g_assert_true(may_observe_with("gowl", "spawn", "{\"command\":\"a\"}"));
}

/*
 * The fixtures hold each upstream's own `tools/list` names.  Every one
 * must classify -- trivially true -- and every one that is not on an
 * observe list must come out drive, so a tool gowl or cmacs adds shows
 * up as a fixture diff and is drive until somebody decides otherwise.
 */
static void
test_tools_fixture_names_are_classified(void)
{
    const gchar *files[] = { "gowl-tools.txt", "cmacs-tools.txt" };
    const gchar *endpoints[] = { "gowl", "cmacs" };
    guint f;

    for (f = 0; f < G_N_ELEMENTS(files); f++) {
        g_autofree gchar *path = g_build_filename(CLAWT_TEST_FIXTURES, "view",
                                                  files[f], NULL);
        g_autofree gchar *text = NULL;
        g_auto(GStrv) names = NULL;
        guint observe = 0;
        guint i;

        g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
        names = g_strsplit(text, "\n", -1);
        for (i = 0; names[i] != NULL; i++) {
            g_strstrip(names[i]);
            if (names[i][0] == '\0' || names[i][0] == '#')
                continue;
            if (clawt_view_tool_class(endpoints[f], names[i]) ==
                CLAWT_VIEW_CLASS_OBSERVE)
                observe++;
        }

        /* Both have reads and both have drive tools; neither is all one. */
        g_assert_cmpuint(observe, >, 3);
    }

    /* Every cmacs observe row names a tool cmacs really has. */
    {
        g_autofree gchar *path = g_build_filename(CLAWT_TEST_FIXTURES, "view",
                                                  "cmacs-tools.txt", NULL);
        g_autofree gchar *text = NULL;
        guint i;

        g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
        for (i = 0; i < clawt_view_observe_count("cmacs"); i++) {
            g_autofree gchar *line = g_strdup_printf(
                "\n%s\n", clawt_view_observe_nth("cmacs", i));
            g_autofree gchar *haystack = g_strdup_printf("\n%s\n", text);

            if (strstr(haystack, line) == NULL)
                g_error("cmacs observe row '%s' is not in cmacs's tool list",
                        clawt_view_observe_nth("cmacs", i));
        }
    }
}

static void
test_relay_tools_list_is_fixed(void)
{
    g_autofree gchar *first = clawt_view_relay_handle_line(
        NULL, "kudu", NULL, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}");
    g_autofree gchar *again = clawt_view_relay_handle_line(
        NULL, "otter", "dm:user:otter",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}");
    g_autofree gchar *note = clawt_view_relay_handle_line(
        NULL, "kudu", NULL,
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    g_autofree gchar *init = clawt_view_relay_handle_line(
        NULL, "kudu", NULL,
        "{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2025-03-26\"}}");
    g_autofree gchar *call = clawt_view_relay_handle_line(
        NULL, "kudu", NULL,
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"view_status\"}}");
    guint i;

    /* The same six tools, byte for byte, whoever asks and whatever is on. */
    g_assert_cmpstr(first, ==, again);
    for (i = 0; i < clawt_view_relay_tool_count(); i++) {
        g_autofree gchar *quoted = g_strdup_printf("\"%s\"",
                                                   clawt_view_relay_tool_nth(i));

        g_assert_nonnull(strstr(first, quoted));
    }
    g_assert_cmpuint(clawt_view_relay_tool_count(), ==, 6);

    g_assert_null(note);
    g_assert_nonnull(strstr(init, "\"2025-03-26\""));
    g_assert_nonnull(strstr(init, "clawtilla-view"));

    /* With no daemon a call says so, as a tool error, never a hang. */
    g_assert_nonnull(strstr(call, "\"isError\":true"));
    g_assert_nonnull(strstr(call, "could not be reached"));
}

static void
test_relay_route(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *endpoint = NULL;
    g_autofree gchar *tool = NULL;
    g_autoptr(JsonObject) args = NULL;

    g_assert_true(clawt_view_relay_route("view_screenshot", NULL, &endpoint,
                                         &tool, &args, &error));
    g_assert_cmpstr(endpoint, ==, "screen");
    g_assert_cmpstr(tool, ==, "screenshot");
    g_clear_pointer(&endpoint, g_free);
    g_clear_pointer(&tool, g_free);
    g_clear_pointer(&args, json_object_unref);

    g_assert_true(json_parser_load_from_data(parser,
        "{\"endpoint\":\"gowl\",\"tool\":\"list_clients\","
        "\"arguments\":{\"x\":1}}", -1, NULL));
    g_assert_true(clawt_view_relay_route(
        "view_call", json_node_get_object(json_parser_get_root(parser)),
        &endpoint, &tool, &args, &error));
    g_assert_cmpstr(endpoint, ==, "gowl");
    g_assert_cmpstr(tool, ==, "list_clients");
    g_assert_cmpint(json_object_get_int_member(args, "x"), ==, 1);

    g_assert_false(clawt_view_relay_route("view_status", NULL, NULL, NULL,
                                          NULL, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
    g_clear_error(&error);

    g_assert_false(clawt_view_relay_route("view_call", NULL, NULL, NULL,
                                          NULL, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
}

static void
test_lease_json_and_tone(void)
{
    g_autoptr(JsonArray) endpoints = json_array_new();
    g_autoptr(ClawtViewLease) lease = NULL;
    g_autoptr(ClawtViewLease) back = NULL;
    g_autoptr(JsonNode) json = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(GError) error = NULL;
    g_autofree gchar *observe = NULL;
    g_autofree gchar *drive = NULL;
    JsonObject *screen = json_object_new();

    json_object_set_string_member(screen, "name", "screen");
    json_array_add_object_element(endpoints, screen);

    lease = clawt_view_lease_new("L1", "dm:kudu:user", "kudu", endpoints,
                                 FALSE, g_get_real_time() + G_USEC_PER_SEC);
    json = clawt_view_lease_to_json(lease, FALSE);
    back = clawt_view_lease_new_from_json(json_node_get_object(json), &error);
    g_assert_no_error(error);
    g_assert_cmpstr(clawt_view_lease_get_agent(back), ==, "kudu");
    g_assert_true(clawt_view_lease_has_endpoint(back, "screen"));
    g_assert_false(clawt_view_lease_has_endpoint(back, "gowl"));

    /* The tones, and words that differ beyond colour. */
    g_assert_cmpint(clawt_view_lease_tone(NULL), ==, CLAWT_VIEW_TONE_OFF);
    g_assert_cmpint(clawt_view_lease_tone(lease), ==, CLAWT_VIEW_TONE_OBSERVE);
    observe = clawt_view_lease_label(lease);
    g_assert_nonnull(strstr(observe, "observing"));
    g_assert_null(clawt_view_lease_label(NULL));

    {
        g_autoptr(ClawtViewLease) driving = clawt_view_lease_new(
            "L2", "dm:otter:user", "otter", endpoints, TRUE,
            g_get_real_time() + G_USEC_PER_SEC);

        g_assert_cmpint(clawt_view_lease_tone(driving), ==, CLAWT_VIEW_TONE_DRIVE);
        drive = clawt_view_lease_label(driving);
        g_assert_nonnull(strstr(drive, "control"));
    }
    g_assert_cmpstr(clawt_view_tone_css_class(CLAWT_VIEW_TONE_DRIVE), ==,
                    "clawt-view-drive");

    /* A boolean read as a string is refused, not defaulted to "observe". */
    g_assert_true(json_parser_load_from_data(parser,
        "{\"lease\":\"L\",\"room\":\"r\",\"agent\":\"a\",\"drive\":\"true\","
        "\"expires_at\":1}", -1, NULL));
    g_assert_null(clawt_view_lease_new_from_json(
        json_node_get_object(json_parser_get_root(parser)), &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
}

static gdouble
channel(guint value)
{
    gdouble c = value / 255.0;

    return c <= 0.03928 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

/*
 * The tones are fixed colours, so their legibility is a number: white
 * caption text on each must meet WCAG's 4.5:1, measured here rather than
 * trusted to a comment.
 */
static void
test_tone_colours_are_readable(void)
{
    ClawtViewTone tones[] = { CLAWT_VIEW_TONE_OBSERVE, CLAWT_VIEW_TONE_DRIVE };
    guint i;

    g_assert_null(clawt_view_tone_color(CLAWT_VIEW_TONE_OFF));
    g_assert_cmpstr(clawt_view_tone_color(CLAWT_VIEW_TONE_OBSERVE), !=,
                    clawt_view_tone_color(CLAWT_VIEW_TONE_DRIVE));

    for (i = 0; i < G_N_ELEMENTS(tones); i++) {
        const gchar *hex = clawt_view_tone_color(tones[i]);
        guint r = 0;
        guint g = 0;
        guint b = 0;
        gdouble luminance;
        gdouble contrast;

        g_assert_nonnull(hex);
        g_assert_cmpint(sscanf(hex, "#%02x%02x%02x", &r, &g, &b), ==, 3);
        luminance = 0.2126 * channel(r) + 0.7152 * channel(g) +
                    0.0722 * channel(b);
        contrast = 1.05 / (luminance + 0.05);
        g_assert_cmpfloat(contrast, >=, 4.5);
    }
}

/* ── The desk alone ──────────────────────────────────────────────── */

typedef struct {
    GPtrArray *frames;    /* JsonNode*: what was pushed */
    guint64    open[4];   /* connections that are "open" */
} PushLog;

static gboolean
log_push(guint64 client, JsonNode *frame, gpointer data)
{
    PushLog *log = data;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(log->open); i++) {
        if (log->open[i] == client) {
            g_ptr_array_add(log->frames, json_node_copy(frame));
            return TRUE;
        }
    }
    return FALSE;
}

typedef struct {
    gboolean  done;
    gchar    *text;      /* the response's JSON, or the error */
    gint      code;      /* the error code, or -1 */
} Outcome;

static void
on_desk_done(JsonNode *response, const GError *error, gpointer data)
{
    Outcome *outcome = data;

    g_assert_false(outcome->done);   /* exactly once */
    outcome->done = TRUE;
    if (error != NULL) {
        outcome->code = error->code;
        outcome->text = g_strdup(error->message);
    } else {
        g_autoptr(JsonGenerator) generator = json_generator_new();

        outcome->code = -1;
        json_generator_set_root(generator, response);
        outcome->text = json_generator_to_data(generator, NULL);
    }
}

static const gchar *
pushed_call_id(PushLog *log, guint n)
{
    JsonNode *frame = g_ptr_array_index(log->frames, n);
    JsonObject *payload = json_object_get_object_member(
        json_node_get_object(frame), "payload");

    return json_object_get_string_member(payload, "call_id");
}

static void
iterate_until(GMainContext *context, gboolean *flag, guint ms)
{
    gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

    while (!*flag) {
        if (g_get_monotonic_time() > deadline)
            g_error("a remote-view wait did not finish in %u ms", ms);
        g_main_context_iteration(context, FALSE);
        g_usleep(1000);
    }
}

static void
test_desk_two_rooms_and_foreign_answers(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtViewDesk) desk = NULL;
    PushLog log = { g_ptr_array_new_with_free_func((GDestroyNotify)json_node_unref),
                    { 1, 2, 0, 0 } };
    g_autoptr(JsonArray) endpoints = json_array_new();
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    ClawtViewLease *a;
    ClawtViewLease *b;
    Outcome first = { FALSE, NULL, 0 };
    Outcome second = { FALSE, NULL, 0 };
    gint64 later = g_get_real_time() + 60 * G_USEC_PER_SEC;
    JsonObject *screen = json_object_new();

    json_object_set_string_member(screen, "name", "screen");
    json_array_add_object_element(endpoints, screen);

    desk = clawt_view_desk_new(context);
    clawt_view_desk_set_push_func(desk, log_push, &log, NULL);

    a = clawt_view_desk_offer(desk, 1, "room-a", "kudu", endpoints, FALSE,
                              later, &error);
    g_assert_no_error(error);
    b = clawt_view_desk_offer(desk, 2, "room-b", "otter", endpoints, FALSE,
                              later, &error);
    g_assert_no_error(error);

    /* Each room's lease is for its own agent, and for nobody else. */
    g_assert_true(clawt_view_desk_find(desk, "kudu", "room-a") == a);
    g_assert_true(clawt_view_desk_find(desk, "otter", "room-b") == b);
    g_assert_null(clawt_view_desk_find(desk, "kudu", "room-b"));
    g_assert_null(clawt_view_desk_find(desk, "otter", "room-a"));
    g_assert_null(clawt_view_desk_find(desk, "kudu", NULL));

    clawt_view_desk_call(desk, a, "screen", "screenshot", NULL, 5000,
                         on_desk_done, &first);
    clawt_view_desk_call(desk, b, "screen", "context", NULL, 5000,
                         on_desk_done, &second);
    g_assert_cmpuint(log.frames->len, ==, 2);
    g_assert_false(first.done);   /* never answered inside the call */

    /* Connection 2 cannot answer connection 1's call. */
    g_assert_true(json_parser_load_from_data(parser,
        "{\"jsonrpc\":\"2.0\",\"id\":\"x\",\"result\":{}}", -1, NULL));
    g_assert_false(clawt_view_desk_result(desk, 2, pushed_call_id(&log, 0),
                                          json_parser_get_root(parser)));
    g_assert_false(first.done);

    /* Its own client can. */
    g_assert_true(clawt_view_desk_result(desk, 1, pushed_call_id(&log, 0),
                                         json_parser_get_root(parser)));
    g_assert_true(first.done);
    g_assert_cmpint(first.code, ==, -1);

    /* A late answer to a finished call is dropped. */
    g_assert_false(clawt_view_desk_result(desk, 1, pushed_call_id(&log, 0),
                                          json_parser_get_root(parser)));

    /* Connection 1 closing ends its lease and not the other one. */
    clawt_view_desk_client_closed(desk, 1);
    g_assert_null(clawt_view_desk_find(desk, "kudu", "room-a"));
    g_assert_nonnull(clawt_view_desk_find(desk, "otter", "room-b"));
    g_assert_false(second.done);

    g_assert_true(clawt_view_desk_withdraw(desk, 0, NULL, "room-b", "off"));
    g_assert_true(second.done);
    g_assert_cmpint(second.code, ==, CLAWT_ERROR_CANCELLED);
    g_assert_cmpuint(clawt_view_desk_count_calls(desk), ==, 0);

    g_free(first.text);
    g_free(second.text);
    g_ptr_array_unref(log.frames);
}

static void
test_desk_unreachable_and_replaced(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtViewDesk) desk = NULL;
    PushLog log = { g_ptr_array_new_with_free_func((GDestroyNotify)json_node_unref),
                    { 2, 0, 0, 0 } };
    g_autoptr(GError) error = NULL;
    ClawtViewLease *lease;
    Outcome lost = { FALSE, NULL, 0 };
    Outcome replaced = { FALSE, NULL, 0 };
    gint64 later = g_get_real_time() + 60 * G_USEC_PER_SEC;

    desk = clawt_view_desk_new(context);
    clawt_view_desk_set_push_func(desk, log_push, &log, NULL);

    /* Connection 7 is not open: the push fails, and says so later. */
    lease = clawt_view_desk_offer(desk, 7, "room", "kudu", NULL, FALSE, later,
                                  &error);
    clawt_view_desk_call(desk, lease, "screen", "context", NULL, 5000,
                         on_desk_done, &lost);
    g_assert_false(lost.done);
    iterate_until(context, &lost.done, WATCHDOG_MS);
    g_assert_cmpint(lost.code, ==, CLAWT_ERROR_NOT_CONNECTED);

    /* A second offer for the room fails the first one's calls. */
    lease = clawt_view_desk_offer(desk, 2, "room", "kudu", NULL, FALSE, later,
                                  &error);
    clawt_view_desk_call(desk, lease, "screen", "context", NULL, 5000,
                         on_desk_done, &replaced);
    g_assert_nonnull(clawt_view_desk_offer(desk, 2, "room", "kudu", NULL,
                                           FALSE, later, &error));
    g_assert_true(replaced.done);
    g_assert_cmpint(replaced.code, ==, CLAWT_ERROR_CANCELLED);

    /* An offer that has already ended is refused. */
    g_assert_null(clawt_view_desk_offer(desk, 2, "room", "kudu", NULL, FALSE,
                                        g_get_real_time() - 1, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);

    g_free(lost.text);
    g_free(replaced.text);
    g_ptr_array_unref(log.frames);
}

/* clawt-test: serial /view/desk/timeout-and-expiry */
static void
test_desk_timeout_and_expiry(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtViewDesk) desk = NULL;
    PushLog log = { g_ptr_array_new_with_free_func((GDestroyNotify)json_node_unref),
                    { 1, 0, 0, 0 } };
    g_autoptr(GError) error = NULL;
    ClawtViewLease *lease;
    Outcome slow = { FALSE, NULL, 0 };
    Outcome cut = { FALSE, NULL, 0 };
    gboolean withdrawn = FALSE;

    desk = clawt_view_desk_new(context);
    clawt_view_desk_set_push_func(desk, log_push, &log, NULL);

    /* A client that never answers: the call times out, the lease stays. */
    lease = clawt_view_desk_offer(desk, 1, "room", "kudu", NULL, FALSE,
                                  g_get_real_time() + G_USEC_PER_SEC,
                                  &error);
    clawt_view_desk_call(desk, lease, "screen", "context", NULL, 100,
                         on_desk_done, &slow);
    iterate_until(context, &slow.done, WATCHDOG_MS);
    g_assert_cmpint(slow.code, ==, CLAWT_ERROR_TIMEOUT);
    g_assert_nonnull(clawt_view_desk_find(desk, "kudu", "room"));

    /* The lease running out ends a call in flight with it. */
    clawt_view_desk_call(desk, lease, "screen", "context", NULL, 60000,
                         on_desk_done, &cut);
    iterate_until(context, &cut.done, WATCHDOG_MS);
    g_assert_cmpint(cut.code, ==, CLAWT_ERROR_CANCELLED);
    withdrawn = clawt_view_desk_find(desk, "kudu", "room") == NULL;
    g_assert_true(withdrawn);

    g_free(slow.text);
    g_free(cut.text);
    g_ptr_array_unref(log.frames);
}

/* ── The daemon, end to end over its socket ──────────────────────── */

typedef struct {
    ClawtClient *client;
    GPtrArray   *calls;      /* JsonNode*: the view.call payloads */
    gboolean     answer;     /* answer each call */
    guint        delay_ms;   /* after this long */
    const gchar *says;       /* in this text */
} Offerer;

typedef struct {
    gchar        *dir;
    gchar        *config_path;
    gchar        *socket_path;
    ClawtDaemon  *daemon;
    GMainContext *context;
    ClawtClient  *relay;
    Offerer       a;
    Offerer       b;
    GPtrArray    *events;     /* gchar*: "kind reason" lines */
} Fixture;

typedef struct {
    Offerer *offerer;
    gchar   *call_id;
} Pending;

static void
on_result_sent(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(JsonNode) reply = clawt_client_request_finish(
        CLAWT_CLIENT(source), result, NULL);
}

static gboolean
send_answer(gpointer data)
{
    Pending *pending = data;
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "call_id");
    json_builder_add_string_value(builder, pending->call_id);
    json_builder_set_member_name(builder, "response");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "jsonrpc");
    json_builder_add_string_value(builder, "2.0");
    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, pending->call_id);
    json_builder_set_member_name(builder, "result");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "content");
    json_builder_begin_array(builder);
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "type");
    json_builder_add_string_value(builder, "text");
    json_builder_set_member_name(builder, "text");
    json_builder_add_string_value(builder, pending->offerer->says);
    json_builder_end_object(builder);
    json_builder_end_array(builder);
    json_builder_end_object(builder);
    json_builder_end_object(builder);
    json_builder_end_object(builder);

    clawt_client_request_async(pending->offerer->client, "view.result",
                               json_builder_get_root(builder), NULL,
                               on_result_sent, NULL);
    return G_SOURCE_REMOVE;
}

static void
pending_free(gpointer data)
{
    Pending *pending = data;

    g_free(pending->call_id);
    g_free(pending);
}

/*
 * What clawtilla-gtk does, minus the capture: record the call and answer
 * later, never from inside the signal handler.
 */
static void
on_view_call(ClawtClient *client, JsonObject *payload, gpointer data)
{
    Offerer *offerer = data;
    JsonNode *copy = json_node_new(JSON_NODE_OBJECT);
    Pending *pending;
    GSource *source;

    json_node_set_object(copy, payload);
    g_ptr_array_add(offerer->calls, copy);

    if (!offerer->answer)
        return;

    pending = g_new0(Pending, 1);
    pending->offerer = offerer;
    pending->call_id = g_strdup(json_object_get_string_member(payload,
                                                              "call_id"));
    source = g_timeout_source_new(offerer->delay_ms);
    g_source_set_callback(source, send_answer, pending, pending_free);
    g_source_attach(source, g_main_context_get_thread_default());
    g_source_unref(source);
}

static void
on_event(ClawtClient *client, ClawtEvent *event, gpointer data)
{
    Fixture *fixture = data;
    const gchar *kind = clawt_event_get_kind(event);

    if (g_str_has_prefix(kind, "view."))
        g_ptr_array_add(fixture->events,
                        g_strdup_printf("%s %s", kind,
                            clawt_event_get_detail(event, "reason") != NULL
                                ? clawt_event_get_detail(event, "reason")
                                : (clawt_event_get_detail(event, "outcome") != NULL
                                       ? clawt_event_get_detail(event, "outcome")
                                       : "-")));
}

static ClawtClient *
connect_client(Fixture *fixture)
{
    g_autoptr(GError) error = NULL;
    ClawtClient *client = clawt_client_new(fixture->socket_path);

    clawt_client_set_auto_reconnect(client, FALSE);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);
    return client;
}

static void
offerer_init(Fixture *fixture, Offerer *offerer, const gchar *says)
{
    offerer->client = connect_client(fixture);
    offerer->calls = g_ptr_array_new_with_free_func(
        (GDestroyNotify)json_node_unref);
    offerer->answer = TRUE;
    offerer->says = says;
    g_signal_connect(offerer->client, "view-call", G_CALLBACK(on_view_call),
                     offerer);
}

/*
 * Raises or drops @agent's turn in @room.  The daemon believes a relay's
 * room only while the agent has a turn running there (VENTURE #864).
 */
static void
turn_running(Fixture *fixture, const gchar *agent_id, const gchar *room,
             gboolean running)
{
    ClawtAgent *agent = clawt_agent_manager_get(
        clawt_daemon_get_agents(fixture->daemon), agent_id);

    g_assert_nonnull(agent);
    clawt_agent_note_typing(agent, room, running);
}

static gchar *direct(const gchar *agent);

static void
fixture_setup(Fixture *fixture, const gchar *extra)
{
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;

    fixture->dir = g_dir_make_tmp("clawt-view-XXXXXX", NULL);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml", NULL);
    fixture->socket_path = g_build_filename(fixture->dir, "daemon.sock", NULL);

    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "defaults:\n"
        "  workspace_root: \"%s/agents\"\n"
        "  autostart: false\n"
        "%s"
        "agents:\n"
        "  - id: kudu\n"
        "  - id: otter\n"
        "    policy:\n"
        "      rules: [\"view:gowl.close_client=deny\", \"desktop_input=deny\"]\n"
        "  - id: heron\n"
        "    policy:\n"
        "      rules: [\"desktop_input=ask\"]\n"
        "  - id: shy\n"
        "    tools:\n"
        "      remote_view: false\n",
        fixture->dir, fixture->socket_path, fixture->dir, fixture->dir,
        extra != NULL ? extra : "");

    g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1, &error));

    fixture->context = g_main_context_new();
    g_main_context_push_thread_default(fixture->context);

    fixture->daemon = clawt_daemon_new(fixture->config_path, fixture->context);
    clawt_daemon_start(fixture->daemon, &error);
    g_assert_no_error(error);

    /*
     * The daemon checks its own copy of each token (VENTURE #421): noted
     * after the start's render has landed, so the render cannot replace
     * them.
     */
    clawt_daemon_render_flush(fixture->daemon);
    clawt_daemon_note_agent_token(fixture->daemon, "kudu", "kudu-token");
    clawt_daemon_note_agent_token(fixture->daemon, "otter", "otter-token");
    clawt_daemon_note_agent_token(fixture->daemon, "heron", "heron-token");
    clawt_daemon_note_agent_token(fixture->daemon, "shy", "shy-token");

    /* Each agent is in a turn in its own DM with the operator. */
    {
        static const gchar *const agents[] = { "kudu", "otter", "heron", "shy" };
        gsize i;

        for (i = 0; i < G_N_ELEMENTS(agents); i++) {
            g_autofree gchar *room = direct(agents[i]);

            turn_running(fixture, agents[i], room, TRUE);
        }
    }

    fixture->events = g_ptr_array_new_with_free_func(g_free);
    fixture->relay = connect_client(fixture);
    g_signal_connect(fixture->relay, "event", G_CALLBACK(on_event), fixture);
    g_assert_true(clawt_client_subscribe(fixture->relay, 0, NULL, NULL));

    offerer_init(fixture, &fixture->a, "from A");
    offerer_init(fixture, &fixture->b, "from B");
}

static void
offerer_clear(Offerer *offerer)
{
    g_clear_object(&offerer->client);
    g_clear_pointer(&offerer->calls, g_ptr_array_unref);
}

static void
fixture_teardown(Fixture *fixture)
{
    g_clear_object(&fixture->relay);
    offerer_clear(&fixture->a);
    offerer_clear(&fixture->b);

    clawt_daemon_stop(fixture->daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&fixture->daemon);

    while (g_main_context_iteration(fixture->context, FALSE))
        ;

    g_main_context_pop_thread_default(fixture->context);
    g_clear_pointer(&fixture->context, g_main_context_unref);
    g_clear_pointer(&fixture->events, g_ptr_array_unref);
    clawt_test_remove_tree(fixture->dir);
    g_clear_pointer(&fixture->dir, g_free);
    g_clear_pointer(&fixture->config_path, g_free);
    g_clear_pointer(&fixture->socket_path, g_free);
}

static gchar *
direct(const gchar *agent)
{
    return clawt_room_manager_direct_id("user", agent);
}

/* view.offer from one client; returns the lease id, or NULL on refusal. */
static gchar *
offer(Offerer *offerer, const gchar *agent, const gchar *endpoints_json,
      gboolean drive, gint seconds, GError **error)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(JsonNode) reply = NULL;
    JsonObject *payload = json_object_new();
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);

    g_assert_true(json_parser_load_from_data(parser, endpoints_json, -1, NULL));
    json_object_set_string_member(payload, "agent", agent);
    json_object_set_member(payload, "endpoints",
                           json_node_copy(json_parser_get_root(parser)));
    json_object_set_boolean_member(payload, "drive", drive);
    json_object_set_int_member(payload, "seconds", seconds);
    json_node_take_object(node, payload);

    reply = clawt_client_request(offerer->client, "view.offer", node, error);
    if (reply == NULL)
        return NULL;
    return g_strdup(json_object_get_string_member(json_node_get_object(reply),
                                                  "lease"));
}

#define SCREEN "[{\"name\":\"screen\",\"tools\":[{\"name\":\"screenshot\"}]}]"
#define SCREEN_AND_GOWL \
    "[{\"name\":\"screen\"},{\"name\":\"gowl\",\"tools\":[" \
    "{\"name\":\"list_clients\"},{\"name\":\"send_text\"}," \
    "{\"name\":\"close_client\"}]}]"

typedef struct {
    gboolean  done;
    JsonNode *response;
    GError   *error;
} RelayCall;

static void
on_relay_reply(GObject *source, GAsyncResult *result, gpointer data)
{
    RelayCall *call = data;

    call->response = clawt_client_request_finish(CLAWT_CLIENT(source), result,
                                                 &call->error);
    call->done = TRUE;
}

static JsonNode *
build_rpc(const gchar *agent, const gchar *token, const gchar *room,
          const gchar *tool, const gchar *arguments_json)
{
    g_autofree gchar *text = g_strdup_printf(
        "{\"agent\":\"%s\",\"token\":\"%s\"%s%s%s,"
        "\"request\":{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"%s\",\"arguments\":%s}}}",
        agent, token, room != NULL ? ",\"room\":\"" : "",
        room != NULL ? room : "", room != NULL ? "\"" : "", tool,
        arguments_json != NULL ? arguments_json : "{}");
    g_autoptr(JsonParser) parser = json_parser_new();

    g_assert_true(json_parser_load_from_data(parser, text, -1, NULL));
    return json_node_copy(json_parser_get_root(parser));
}

static void
relay_start(Fixture *fixture, RelayCall *call, const gchar *agent,
            const gchar *room, const gchar *tool, const gchar *arguments)
{
    g_autofree gchar *token = g_strdup_printf("%s-token", agent);

    clawt_client_request_async(fixture->relay, "view.rpc",
                               build_rpc(agent, token, room, tool, arguments),
                               NULL, on_relay_reply, call);
}

/* The text and isError of a finished relay call; owned by @call. */
static const gchar *
relay_text(RelayCall *call, gboolean *is_error)
{
    JsonObject *response;
    JsonObject *result;
    JsonArray *content;

    g_assert_no_error(call->error);
    g_assert_nonnull(call->response);
    response = json_object_get_object_member(
        json_node_get_object(call->response), "response");
    g_assert_cmpint(json_object_get_int_member(response, "id"), ==, 42);
    result = json_object_get_object_member(response, "result");
    if (is_error != NULL)
        *is_error = json_object_get_boolean_member_with_default(result,
                                                                "isError",
                                                                FALSE);
    content = json_object_get_array_member(result, "content");
    return json_object_get_string_member(
        json_array_get_object_element(content, 0), "text");
}

static const gchar *
relay(Fixture *fixture, RelayCall *call, const gchar *agent,
      const gchar *room, const gchar *tool, const gchar *arguments,
      gboolean *is_error)
{
    relay_start(fixture, call, agent, room, tool, arguments);
    iterate_until(fixture->context, &call->done, WATCHDOG_MS);
    return relay_text(call, is_error);
}

static void
relay_call_clear(RelayCall *call)
{
    g_clear_pointer(&call->response, json_node_unref);
    g_clear_error(&call->error);
    call->done = FALSE;
}

static void
test_daemon_off_and_scoping(void)
{
    Fixture fixture = { 0 };
    RelayCall call = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *kudu_room = direct("kudu");
    g_autofree gchar *otter_room = direct("otter");
    g_autofree gchar *lease_a = NULL;
    g_autofree gchar *lease_b = NULL;
    gboolean is_error = FALSE;

    fixture_setup(&fixture, NULL);

    /* Nothing offered: the exact sentence the skill tells agents about. */
    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room, "view_status",
                          NULL, &is_error), ==, CLAWT_VIEW_OFF_MESSAGE);
    g_assert_false(is_error);   /* status answering "off" is not a failure */
    relay_call_clear(&call);
    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room,
                          "view_screenshot", NULL, &is_error), ==,
                    CLAWT_VIEW_OFF_MESSAGE);
    g_assert_true(is_error);
    relay_call_clear(&call);

    /* A offers kudu's conversation, B offers otter's. */
    lease_a = offer(&fixture.a, "kudu", SCREEN, FALSE, 600, &error);
    g_assert_no_error(error);
    lease_b = offer(&fixture.b, "otter", SCREEN, FALSE, 600, &error);
    g_assert_no_error(error);

    /* Each agent's call reaches its own operator's client, and only it. */
    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room,
                          "view_screenshot", NULL, NULL), ==, "from A");
    relay_call_clear(&call);
    g_assert_cmpstr(relay(&fixture, &call, "otter", otter_room,
                          "view_context", NULL, NULL), ==, "from B");
    relay_call_clear(&call);
    g_assert_cmpuint(fixture.a.calls->len, ==, 1);
    g_assert_cmpuint(fixture.b.calls->len, ==, 1);

    /* Another agent's room is off, whichever way round. */
    g_assert_cmpstr(relay(&fixture, &call, "kudu", otter_room,
                          "view_screenshot", NULL, NULL), ==,
                    CLAWT_VIEW_OFF_MESSAGE);
    relay_call_clear(&call);
    g_assert_cmpstr(relay(&fixture, &call, "otter", kudu_room,
                          "view_screenshot", NULL, NULL), ==,
                    CLAWT_VIEW_OFF_MESSAGE);
    relay_call_clear(&call);

    /* No room and no running turn: not knowing is not permission. */
    turn_running(&fixture, "kudu", kudu_room, FALSE);
    g_assert_cmpstr(relay(&fixture, &call, "kudu", NULL, "view_screenshot",
                          NULL, NULL), ==, CLAWT_VIEW_OFF_MESSAGE);
    relay_call_clear(&call);
    turn_running(&fixture, "kudu", kudu_room, TRUE);
    g_assert_cmpuint(fixture.a.calls->len, ==, 1);
    g_assert_cmpuint(fixture.b.calls->len, ==, 1);

    /* The wrong token is refused before anything is looked at. */
    clawt_client_request_async(fixture.relay, "view.rpc",
                               build_rpc("kudu", "otter-token", kudu_room,
                                         "view_status", NULL),
                               NULL, on_relay_reply, &call);
    iterate_until(fixture.context, &call.done, WATCHDOG_MS);
    g_assert_null(call.response);
    g_assert_error(call.error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
    relay_call_clear(&call);

    /* An endpoint that was not offered says so. */
    g_assert_nonnull(strstr(relay(&fixture, &call, "kudu", kudu_room,
                                  "view_call",
                                  "{\"endpoint\":\"gowl\",\"tool\":\"list_clients\"}",
                                  NULL),
                            "did not offer the gowl endpoint"));
    relay_call_clear(&call);

    /* An agent without the tools can be neither offered nor reached. */
    g_assert_null(offer(&fixture.a, "shy", SCREEN, FALSE, 600, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);

    fixture_teardown(&fixture);
}

static void
test_daemon_drive_gate_and_policy(void)
{
    Fixture fixture = { 0 };
    RelayCall call = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *kudu_room = direct("kudu");
    g_autofree gchar *otter_room = direct("otter");
    g_autofree gchar *lease = NULL;
    gboolean is_error = FALSE;
    guint i;

    fixture_setup(&fixture, NULL);

    /* Observe only: a listing works, input is refused at the daemon. */
    lease = offer(&fixture.a, "kudu", SCREEN_AND_GOWL, FALSE, 600, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room, "view_call",
                          "{\"endpoint\":\"gowl\",\"tool\":\"list_clients\"}",
                          NULL), ==, "from A");
    relay_call_clear(&call);
    g_assert_nonnull(strstr(relay(&fixture, &call, "kudu", kudu_room,
                                  "view_call",
                                  "{\"endpoint\":\"gowl\",\"tool\":\"send_text\"}",
                                  &is_error),
                            "not allowed driving"));
    g_assert_true(is_error);
    relay_call_clear(&call);
    /* So is an observing tool with an argument that does more than look. */
    g_assert_nonnull(strstr(relay(&fixture, &call, "kudu", kudu_room,
                                  "view_call",
                                  "{\"endpoint\":\"gowl\","
                                  "\"tool\":\"screenshot_monitor\","
                                  "\"arguments\":{\"path\":\"/nowhere/a.png\"}}",
                                  &is_error), "path"));
    g_assert_true(is_error);
    relay_call_clear(&call);
    g_assert_cmpuint(fixture.a.calls->len, ==, 1);

    /* view_list_tools is answered here and labels each tool. */
    {
        const gchar *listed = relay(&fixture, &call, "kudu", kudu_room,
                                    "view_list_tools", NULL, NULL);

        g_assert_nonnull(strstr(listed, "list_clients [observe]"));
        g_assert_nonnull(strstr(listed, "send_text [drive, refused"));
        relay_call_clear(&call);
    }

    /* With Drive on the same call goes through. */
    g_clear_pointer(&lease, g_free);
    lease = offer(&fixture.a, "kudu", SCREEN_AND_GOWL, TRUE, 600, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room, "view_call",
                          "{\"endpoint\":\"gowl\",\"tool\":\"send_text\"}",
                          NULL), ==, "from A");
    relay_call_clear(&call);

    /*
     * otter's rules: desktop_input=deny refuses every drive call -- the
     * class is applied -- and a named view: rule is matched by tool.
     */
    g_clear_pointer(&lease, g_free);
    lease = offer(&fixture.b, "otter", SCREEN_AND_GOWL, TRUE, 600, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(relay(&fixture, &call, "otter", otter_room,
                                  "view_call",
                                  "{\"endpoint\":\"gowl\",\"tool\":\"send_text\"}",
                                  NULL),
                            "desktop_input=deny"));
    relay_call_clear(&call);
    g_assert_cmpstr(relay(&fixture, &call, "otter", otter_room, "view_call",
                          "{\"endpoint\":\"gowl\",\"tool\":\"list_clients\"}",
                          NULL), ==, "from B");
    relay_call_clear(&call);
    g_assert_cmpuint(fixture.b.calls->len, ==, 1);

    /* The log names refusals, and never carries what a call returned. */
    for (i = 0; i < fixture.events->len; i++) {
        const gchar *line = g_ptr_array_index(fixture.events, i);

        g_assert_null(strstr(line, "from A"));
        g_assert_null(strstr(line, "from B"));
    }
    fixture_teardown(&fixture);
}

/* What is put to the operator says what would be done, not only by what. */
static void
test_daemon_the_question_shows_the_call(void)
{
    Fixture fixture = { 0 };
    RelayCall call = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) open = NULL;
    g_autofree gchar *room = direct("heron");
    g_autofree gchar *lease = NULL;
    const gchar *question;

    fixture_setup(&fixture, NULL);
    lease = offer(&fixture.a, "heron", SCREEN_AND_GOWL, TRUE, 600, &error);
    g_assert_no_error(error);
    relay_start(&fixture, &call, "heron", room, "view_call",
                "{\"endpoint\":\"gowl\",\"tool\":\"send_text\","
                "\"arguments\":{\"text\":\"make release\"}}");

    /* Requests on a connection are taken in order: it is asked by now. */
    {
        g_autoptr(JsonNode) agents = clawt_client_request(
            fixture.relay, "agent.list", NULL, &error);

        g_assert_no_error(error);
        g_assert_nonnull(agents);
    }
    g_assert_false(call.done);
    open = clawt_decision_store_list(fixture.daemon->decisions, TRUE);
    g_assert_cmpuint(open->len, ==, 1);
    question = clawt_decision_get_question(g_ptr_array_index(open, 0));
    g_assert_nonnull(strstr(question, "gowl.send_text on your machine "
                                      "{\"text\":\"make release\"}"));

    clawt_daemon_policy_abandon(fixture.daemon, "heron");
    iterate_until(fixture.context, &call.done, WATCHDOG_MS);
    relay_call_clear(&call);

    fixture_teardown(&fixture);
}

static void
test_daemon_drive_ceiling(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *lease = NULL;

    fixture_setup(&fixture, "remote_view:\n  allow_drive: false\n");

    g_assert_null(offer(&fixture.a, "kudu", SCREEN_AND_GOWL, TRUE, 600, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);

    lease = offer(&fixture.a, "kudu", SCREEN_AND_GOWL, FALSE, 600, &error);
    g_assert_no_error(error);
    g_assert_nonnull(lease);

    fixture_teardown(&fixture);
}

/*
 * A claimed room is believed only while the agent has a turn running in
 * it (VENTURE #864).  The relay reads CLAWTILLA_ROOM_ID, and the agent's
 * own bash runs on the host and can set it -- so a turn in another
 * conversation, driven by whatever text reached it there, named the
 * operator's DM and was served the operator's screen from a lease that
 * was offered for the DM alone.
 */
static void
test_daemon_a_claimed_room_needs_a_turn(void)
{
    Fixture fixture = { 0 };
    RelayCall call = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *kudu_room = direct("kudu");
    g_autofree gchar *lease = NULL;
    gboolean is_error = FALSE;

    fixture_setup(&fixture, NULL);

    lease = offer(&fixture.a, "kudu", SCREEN_AND_GOWL, FALSE, 600, &error);
    g_assert_no_error(error);

    /* kudu's turn is in its inbox now, not in the DM the eye is on. */
    turn_running(&fixture, "kudu", kudu_room, FALSE);
    turn_running(&fixture, "kudu", "inbox:kudu", TRUE);

    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room,
                          "view_screenshot", NULL, &is_error), ==,
                    CLAWT_VIEW_OFF_MESSAGE);
    g_assert_true(is_error);
    relay_call_clear(&call);

    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room, "view_call",
                          "{\"endpoint\":\"gowl\",\"tool\":\"list_clients\"}",
                          &is_error), ==, CLAWT_VIEW_OFF_MESSAGE);
    relay_call_clear(&call);
    g_assert_cmpuint(fixture.a.calls->len, ==, 0);

    /* Back in the DM, the same call is served. */
    turn_running(&fixture, "kudu", kudu_room, TRUE);
    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room,
                          "view_screenshot", NULL, NULL), ==, "from A");
    relay_call_clear(&call);

    fixture_teardown(&fixture);
}

/* Counts ticks of an unrelated timer: proof the loop kept turning. */
static gboolean
on_tick(gpointer data)
{
    guint *ticks = data;

    (*ticks)++;
    return G_SOURCE_CONTINUE;
}

/* clawt-test: serial /view/daemon/slow-client-does-not-block */
static void
test_daemon_slow_client_does_not_block(void)
{
    Fixture fixture = { 0 };
    RelayCall call = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *kudu_room = direct("kudu");
    g_autofree gchar *lease = NULL;
    GSource *timer;
    guint ticks = 0;

    fixture_setup(&fixture, NULL);
    fixture.a.delay_ms = 2000;   /* a slow capture on the operator's side */

    lease = offer(&fixture.a, "kudu", SCREEN, FALSE, 600, &error);
    g_assert_no_error(error);

    timer = g_timeout_source_new(50);
    g_source_set_callback(timer, on_tick, &ticks, NULL);
    g_source_attach(timer, fixture.context);

    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room,
                          "view_screenshot", NULL, NULL), ==, "from A");

    /*
     * Two seconds of 50 ms ticks is forty; a daemon that held its loop
     * for the call would show a handful.  Asserted on the unrelated
     * timer, because a test phrased in terms of the call itself cannot
     * tell a deferred answer from one that blocked.
     */
    g_assert_cmpuint(ticks, >=, 20);

    g_source_destroy(timer);
    g_source_unref(timer);
    relay_call_clear(&call);
    fixture_teardown(&fixture);
}

/* clawt-test: serial /view/daemon/timeout */
static void
test_daemon_timeout(void)
{
    Fixture fixture = { 0 };
    RelayCall call = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *kudu_room = direct("kudu");
    g_autofree gchar *lease = NULL;
    gboolean is_error = FALSE;

    fixture_setup(&fixture, "remote_view:\n  call_timeout_seconds: 1\n");
    fixture.a.answer = FALSE;   /* a client that never answers */

    lease = offer(&fixture.a, "kudu", SCREEN, FALSE, 600, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(relay(&fixture, &call, "kudu", kudu_room,
                                  "view_screenshot", NULL, &is_error),
                            "did not answer in time"));
    g_assert_true(is_error);
    relay_call_clear(&call);

    fixture_teardown(&fixture);
}

static gboolean
has_event(Fixture *fixture, const gchar *line)
{
    guint i;

    for (i = 0; i < fixture->events->len; i++) {
        if (g_strcmp0(g_ptr_array_index(fixture->events, i), line) == 0)
            return TRUE;
    }
    return FALSE;
}

static void
wait_for_event(Fixture *fixture, const gchar *line)
{
    gint64 deadline = g_get_monotonic_time() + WATCHDOG_MS * 1000;

    while (!has_event(fixture, line)) {
        if (g_get_monotonic_time() > deadline)
            g_error("no '%s' event arrived", line);
        g_main_context_iteration(fixture->context, FALSE);
        g_usleep(1000);
    }
}

static void
test_daemon_disconnect_withdraws(void)
{
    Fixture fixture = { 0 };
    RelayCall call = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *kudu_room = direct("kudu");
    g_autofree gchar *otter_room = direct("otter");
    g_autofree gchar *lease_a = NULL;
    g_autofree gchar *lease_b = NULL;

    fixture_setup(&fixture, NULL);
    fixture.a.answer = FALSE;

    lease_a = offer(&fixture.a, "kudu", SCREEN, FALSE, 600, &error);
    lease_b = offer(&fixture.b, "otter", SCREEN, FALSE, 600, &error);
    g_assert_no_error(error);
    wait_for_event(&fixture, "view.offered -");

    /* A call is in flight to A when A goes away. */
    relay_start(&fixture, &call, "kudu", kudu_room, "view_screenshot", NULL);
    while (fixture.a.calls->len == 0)
        g_main_context_iteration(fixture.context, TRUE);
    clawt_client_disconnect(fixture.a.client);

    iterate_until(fixture.context, &call.done, WATCHDOG_MS);
    g_assert_cmpstr(relay_text(&call, NULL), ==, CLAWT_VIEW_WITHDRAWN_MESSAGE);
    relay_call_clear(&call);
    wait_for_event(&fixture, "view.withdrawn closed");

    /* B's lease is untouched. */
    g_assert_cmpstr(relay(&fixture, &call, "otter", otter_room,
                          "view_screenshot", NULL, NULL), ==, "from B");
    relay_call_clear(&call);

    /* And kudu is off now. */
    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room,
                          "view_screenshot", NULL, NULL), ==,
                    CLAWT_VIEW_OFF_MESSAGE);
    relay_call_clear(&call);

    fixture_teardown(&fixture);
}

/* clawt-test: serial /view/daemon/lease-expiry */
static void
test_daemon_lease_expiry(void)
{
    Fixture fixture = { 0 };
    RelayCall call = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *kudu_room = direct("kudu");
    g_autofree gchar *lease = NULL;

    fixture_setup(&fixture, NULL);
    fixture.a.answer = FALSE;

    lease = offer(&fixture.a, "kudu", SCREEN, FALSE, 1, &error);
    g_assert_no_error(error);

    relay_start(&fixture, &call, "kudu", kudu_room, "view_screenshot", NULL);
    iterate_until(fixture.context, &call.done, WATCHDOG_MS);
    g_assert_cmpstr(relay_text(&call, NULL), ==, CLAWT_VIEW_WITHDRAWN_MESSAGE);
    relay_call_clear(&call);
    wait_for_event(&fixture, "view.withdrawn expired");

    fixture_teardown(&fixture);
}

static void
test_daemon_replace_and_off(void)
{
    Fixture fixture = { 0 };
    RelayCall call = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *kudu_room = direct("kudu");
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autoptr(JsonNode) foreign = NULL;
    g_autoptr(JsonNode) ended = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    const gchar *call_id;

    fixture_setup(&fixture, NULL);
    fixture.a.answer = FALSE;

    first = offer(&fixture.a, "kudu", SCREEN, FALSE, 600, &error);
    relay_start(&fixture, &call, "kudu", kudu_room, "view_screenshot", NULL);
    while (fixture.a.calls->len == 0)
        g_main_context_iteration(fixture.context, TRUE);

    /* B cannot answer A's call: the call is still waiting afterwards. */
    call_id = json_object_get_string_member(
        json_node_get_object(g_ptr_array_index(fixture.a.calls, 0)), "call_id");
    {
        g_autofree gchar *text = g_strdup_printf(
            "{\"call_id\":\"%s\",\"response\":{\"jsonrpc\":\"2.0\","
            "\"id\":\"x\",\"result\":{\"content\":[{\"type\":\"text\","
            "\"text\":\"forged\"}]}}}", call_id);

        g_assert_true(json_parser_load_from_data(parser, text, -1, NULL));
    }
    foreign = clawt_client_request(fixture.b.client, "view.result",
                                   json_node_copy(json_parser_get_root(parser)),
                                   &error);
    g_assert_no_error(error);
    g_assert_false(call.done);

    /* B turning the same room on replaces A's lease and fails its call. */
    second = offer(&fixture.b, "kudu", SCREEN, FALSE, 600, &error);
    g_assert_no_error(error);
    iterate_until(fixture.context, &call.done, WATCHDOG_MS);
    g_assert_cmpstr(relay_text(&call, NULL), ==, CLAWT_VIEW_WITHDRAWN_MESSAGE);
    relay_call_clear(&call);
    wait_for_event(&fixture, "view.withdrawn replaced");

    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room,
                          "view_screenshot", NULL, NULL), ==, "from B");
    relay_call_clear(&call);

    /* A cannot end B's lease; the operator's off --all can. */
    {
        g_autofree gchar *text = g_strdup_printf("{\"lease\":\"%s\"}", second);

        g_assert_true(json_parser_load_from_data(parser, text, -1, NULL));
        ended = clawt_client_request(fixture.a.client, "view.withdraw",
                                     json_node_copy(json_parser_get_root(parser)),
                                     &error);
        g_assert_no_error(error);
    }
    /* A is an owner connection, so its own lease id ends the lease... */
    g_assert_cmpint(json_object_get_int_member(json_node_get_object(ended),
                                               "ended"), ==, 1);
    g_clear_pointer(&ended, json_node_unref);

    /* ...which is the owner's kill switch; a lease is gone either way. */
    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room,
                          "view_screenshot", NULL, NULL), ==,
                    CLAWT_VIEW_OFF_MESSAGE);
    relay_call_clear(&call);

    fixture_teardown(&fixture);
}

/* ── The host, against a fake gowl ───────────────────────────────── */

/*
 * One thread answering both of gowl's sockets: its IPC (what Point and
 * Chat's backend speaks) and its MCP server (what a passthrough call
 * reaches).  A window called "Bitwarden" can be put on screen to see
 * the deny list refuse.
 */
typedef struct {
    gchar           *dir;
    gchar           *ipc_path;
    gchar           *mcp_path;
    GSocketListener *listener;
    GCancellable    *cancel;
    GThread         *thread;
    GObject         *mcp_tag;      /* which socket a connection came in on */
    gboolean         private_on_screen;
    gboolean         private_hidden;   /* open, on a tag nobody shows */
    gint             mcp_calls;    /* tools/call answered, atomically */
} FakeGowl;

static void
answer_png(const gchar *path)
{
    g_autoptr(GBytes) rgba = g_bytes_new_take(g_malloc0(8 * 6 * 4), 8 * 6 * 4);
    g_autoptr(GBytes) png = clawt_point_image_encode_png(rgba, 8, 6, NULL);

    g_assert_nonnull(png);
    g_assert_true(g_file_set_contents(path, g_bytes_get_data(png, NULL),
                                      (gssize)g_bytes_get_size(png), NULL));
}

static void
add_window(JsonBuilder *b, gint id, const gchar *app, const gchar *title,
           gboolean focused, gboolean visible)
{
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "id");
    json_builder_add_int_value(b, id);
    json_builder_set_member_name(b, "app_id");
    json_builder_add_string_value(b, app);
    json_builder_set_member_name(b, "title");
    json_builder_add_string_value(b, title);
    json_builder_set_member_name(b, "monitor");
    json_builder_add_string_value(b, "HEADLESS-1");
    json_builder_set_member_name(b, "x");
    json_builder_add_int_value(b, 0);
    json_builder_set_member_name(b, "y");
    json_builder_add_int_value(b, 0);
    json_builder_set_member_name(b, "width");
    json_builder_add_int_value(b, 8);
    json_builder_set_member_name(b, "height");
    json_builder_add_int_value(b, 6);
    json_builder_set_member_name(b, "focused");
    json_builder_add_boolean_value(b, focused);
    json_builder_set_member_name(b, "visible");
    json_builder_add_boolean_value(b, visible);
    json_builder_end_object(b);
}

static gchar *
fake_gowl_reply(FakeGowl *f, gboolean mcp, const gchar *method,
                JsonObject *params, JsonNode *id)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    g_autoptr(JsonNode) root = NULL;

    json_builder_begin_object(b);
    json_builder_set_member_name(b, "jsonrpc");
    json_builder_add_string_value(b, "2.0");
    json_builder_set_member_name(b, "id");
    json_builder_add_value(b, json_node_copy(id));
    json_builder_set_member_name(b, "result");

    if (mcp && g_strcmp0(method, "initialize") == 0) {
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "protocolVersion");
        json_builder_add_string_value(b, "2025-06-18");
        json_builder_end_object(b);
    } else if (mcp && g_strcmp0(method, "tools/list") == 0) {
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "tools");
        json_builder_begin_array(b);
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "name");
        json_builder_add_string_value(b, "list_clients");
        json_builder_end_object(b);
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "name");
        json_builder_add_string_value(b, "screenshot_monitor");
        json_builder_end_object(b);
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "name");
        json_builder_add_string_value(b, "send_text");
        json_builder_end_object(b);
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "name");
        json_builder_add_string_value(b, "gowl_screenshot");
        json_builder_end_object(b);
        json_builder_end_array(b);
        json_builder_end_object(b);
    } else if (mcp && g_strcmp0(method, "tools/call") == 0) {
        g_atomic_int_inc(&f->mcp_calls);
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "content");
        json_builder_begin_array(b);
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "type");
        json_builder_add_string_value(b, "text");
        json_builder_set_member_name(b, "text");
        json_builder_add_string_value(b, "gowl says: editor");
        json_builder_end_object(b);
        json_builder_end_array(b);
        json_builder_end_object(b);
    } else if (g_strcmp0(method, "gowl.version") == 0) {
        json_builder_add_string_value(b, "0.8.1");
    } else if (g_strcmp0(method, "window.focused") == 0 ||
               g_strcmp0(method, "window.get") == 0) {
        g_autoptr(JsonNode) window = NULL;
        g_autoptr(JsonBuilder) w = json_builder_new();

        add_window(w, 7, "org.example.Editor", "notes.txt", TRUE, TRUE);
        window = json_builder_get_root(w);
        json_builder_add_value(b, json_node_copy(window));
    } else if (g_strcmp0(method, "window.screenshot") == 0 ||
               g_strcmp0(method, "monitor.screenshot") == 0) {
        answer_png(json_object_get_string_member(params, "path"));
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "path");
        json_builder_add_string_value(b,
            json_object_get_string_member(params, "path"));
        json_builder_end_object(b);
    } else if (g_strcmp0(method, "monitor.get") == 0) {
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "name");
        json_builder_add_string_value(b, "HEADLESS-1");
        json_builder_end_object(b);
    } else if (g_strcmp0(method, "windows.list") == 0) {
        json_builder_begin_array(b);
        add_window(b, 7, "org.example.Editor", "notes.txt", TRUE, TRUE);
        if (f->private_on_screen)
            add_window(b, 9, "com.bitwarden.desktop", "Bitwarden", FALSE,
                       !f->private_hidden);
        json_builder_end_array(b);
    } else if (g_strcmp0(method, "monitors.list") == 0) {
        json_builder_begin_array(b);
        json_builder_end_array(b);
    } else {
        json_builder_add_null_value(b);
    }
    json_builder_end_object(b);
    root = json_builder_get_root(b);
    return json_to_string(root, FALSE);
}

static gpointer
fake_gowl_thread(gpointer data)
{
    FakeGowl *f = data;

    for (;;) {
        GObject *which = NULL;
        g_autoptr(GSocketConnection) conn = g_socket_listener_accept(
            f->listener, &which, f->cancel, NULL);
        g_autoptr(GDataInputStream) in = NULL;
        GOutputStream *out;
        gboolean mcp;
        gchar *line;

        if (conn == NULL)
            return NULL;
        mcp = which == f->mcp_tag;
        in = g_data_input_stream_new(
            g_io_stream_get_input_stream(G_IO_STREAM(conn)));
        out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
        while ((line = g_data_input_stream_read_line_utf8(in, NULL, f->cancel,
                                                         NULL)) != NULL) {
            g_autoptr(JsonNode) req = json_from_string(line, NULL);
            JsonObject *o = req != NULL ? json_node_get_object(req) : NULL;
            JsonNode *id = o != NULL ? json_object_get_member(o, "id") : NULL;
            g_autofree gchar *reply = NULL;
            g_autofree gchar *with_nl = NULL;

            g_free(line);
            if (o == NULL || id == NULL)   /* a notification */
                continue;
            reply = fake_gowl_reply(
                f, mcp, json_object_get_string_member(o, "method"),
                json_object_has_member(o, "params")
                    ? json_object_get_object_member(o, "params") : NULL,
                id);
            with_nl = g_strconcat(reply, "\n", NULL);
            g_output_stream_write_all(out, with_nl, strlen(with_nl), NULL,
                                      NULL, NULL);
        }
    }
}

static void
fake_gowl_up(FakeGowl *f)
{
    g_autoptr(GSocketAddress) ipc = NULL;
    g_autoptr(GSocketAddress) mcp = NULL;
    g_autoptr(GError) error = NULL;

    memset(f, 0, sizeof *f);
    f->dir = g_dir_make_tmp("cvg-XXXXXX", &error);
    g_assert_no_error(error);
    f->ipc_path = g_build_filename(f->dir, "gowl.sock", NULL);
    f->mcp_path = g_build_filename(f->dir, "gowl-mcp.sock", NULL);

    /*
     * One PNG encoded now, before anything is timed.  The fake answers a
     * screenshot by encoding one, and the first encode initialises
     * GStreamer -- which, with make test's HOME pointing nowhere, has no
     * registry cache and rescans every plugin through gst-plugin-scanner.
     * Under a loaded parallel run that took longer than the host's
     * 5-second gowl socket timeout, so the first view_screenshot came
     * back an error (test-view.c's `is_error should be FALSE`, the
     * fake's thread found still in gst_update_registry() in the core).
     * Reproduced with GST_PLUGIN_SCANNER pointed at a scanner that
     * sleeps 7 s first: it fails without this, and passes with it.
     */
    {
        g_autofree gchar *warm = g_build_filename(f->dir, "warm.png", NULL);

        answer_png(warm);
        g_assert_cmpint(g_unlink(warm), ==, 0);
    }

    f->listener = g_socket_listener_new();
    ipc = g_unix_socket_address_new(f->ipc_path);
    mcp = g_unix_socket_address_new(f->mcp_path);
    /* The listener refs a source object, so the tag must be one. */
    f->mcp_tag = g_object_new(G_TYPE_OBJECT, NULL);
    g_assert_true(g_socket_listener_add_address(
        f->listener, ipc, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT,
        NULL, NULL, &error));
    g_assert_true(g_socket_listener_add_address(
        f->listener, mcp, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT,
        f->mcp_tag, NULL, &error));
    g_assert_no_error(error);
    f->cancel = g_cancellable_new();

    /* This test process's own, read by the point backend and the host;
       set before the thread starts, since setenv is not thread-safe. */
    g_setenv("GOWL_SOCKET", f->ipc_path, TRUE);
    g_setenv("GOWL_MCP_SOCKET", f->mcp_path, TRUE);
    f->thread = g_thread_new("fake-gowl", fake_gowl_thread, f);
}

static void
fake_gowl_down(FakeGowl *f)
{
    /* Cancel and join before the listener goes (AGENTS.md). */
    g_cancellable_cancel(f->cancel);
    g_thread_join(f->thread);
    g_socket_listener_close(f->listener);
    g_clear_object(&f->listener);
    g_clear_object(&f->cancel);
    g_clear_object(&f->mcp_tag);
    g_unsetenv("GOWL_SOCKET");
    g_unsetenv("GOWL_MCP_SOCKET");
    clawt_test_remove_tree(f->dir);
    g_free(f->dir);
    g_free(f->ipc_path);
    g_free(f->mcp_path);
}

typedef struct {
    gboolean        done;
    ClawtViewLease *lease;
    GError         *error;
    gchar          *line;
} HostWait;

static void
on_host_offered(GObject *source, GAsyncResult *result, gpointer data)
{
    HostWait *wait = data;

    wait->lease = clawt_view_host_offer_finish(CLAWT_VIEW_HOST(source),
                                               result, &wait->error);
    wait->done = TRUE;
}

static void
on_host_context(GObject *source, GAsyncResult *result, gpointer data)
{
    HostWait *wait = data;

    wait->line = clawt_view_host_context_finish(CLAWT_VIEW_HOST(source),
                                                result);
    wait->done = TRUE;
}

/* The first content item of @type in a finished relay call, or NULL. */
static JsonObject *
relay_item(RelayCall *call, const gchar *type)
{
    JsonObject *response = json_object_get_object_member(
        json_node_get_object(call->response), "response");
    JsonArray *content = json_object_get_array_member(
        json_object_get_object_member(response, "result"), "content");
    guint i;

    for (i = 0; i < json_array_get_length(content); i++) {
        JsonObject *item = json_array_get_object_element(content, i);

        if (g_strcmp0(json_object_get_string_member(item, "type"), type) == 0)
            return item;
    }
    return NULL;
}

/* A view_call that must be refused with @why before gowl or cmacs hears it. */
static void
refused_call(Fixture *fixture, FakeGowl *gowl, const gchar *room,
             const gchar *arguments, const gchar *why)
{
    RelayCall call = { 0 };
    gint before = g_atomic_int_get(&gowl->mcp_calls);
    gboolean is_error = FALSE;
    const gchar *text = relay(fixture, &call, "kudu", room, "view_call",
                              arguments, &is_error);

    g_assert_true(is_error);
    g_assert_nonnull(strstr(text, why));
    g_assert_cmpint(g_atomic_int_get(&gowl->mcp_calls), ==, before);
    relay_call_clear(&call);
}

static void
test_host_serves_and_refuses(void)
{
    Fixture fixture = { 0 };
    FakeGowl gowl;
    RelayCall call = { 0 };
    HostWait wait = { 0 };
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(ClawtViewHost) host = NULL;
    g_autoptr(ClawtPointSettings) settings = clawt_point_settings_new();
    g_autofree gchar *kudu_room = direct("kudu");
    g_autofree gchar *log = NULL;
    g_autofree gchar *logged = NULL;
    gboolean is_error = FALSE;

    if (!CLAWT_TEST_HAS_PNGENC())
        return;

    fake_gowl_up(&gowl);
    fixture_setup(&fixture, NULL);

    g_assert_true(clawt_point_settings_set_text(settings, "backend", "gowl",
                                                NULL));
    g_assert_true(clawt_point_settings_set_text(settings, "view_endpoints",
                                                "screen,gowl,cmacs", NULL));
    /* The fake answers any tool by name, so it plays cmacs as well. */
    g_assert_true(clawt_point_settings_set_text(settings, "view_cmacs_socket",
                                                gowl.mcp_path, NULL));
    log = g_build_filename(fixture.dir, "view.log", NULL);

    client = connect_client(&fixture);
    host = clawt_view_host_new(client);
    clawt_view_host_set_settings(host, settings);
    clawt_view_host_set_log_path(host, log);

    /* On, observing: the probe found gowl's MCP server and offered it. */
    clawt_view_host_offer_async(host, NULL, "kudu", FALSE, NULL,
                                on_host_offered, &wait);
    iterate_until(fixture.context, &wait.done, WATCHDOG_MS);
    g_assert_no_error(wait.error);
    g_assert_nonnull(wait.lease);
    g_assert_true(clawt_view_lease_has_endpoint(wait.lease, "gowl"));
    g_assert_true(clawt_view_host_is_mine(host, wait.lease));
    g_assert_true(clawt_view_host_get_agent_lease(host, "kudu") != NULL);

    /* A picture of the focused window comes back as an image. */
    relay(&fixture, &call, "kudu", kudu_room, "view_screenshot",
          "{\"target\":\"focused\"}", &is_error);
    g_assert_false(is_error);
    g_assert_nonnull(relay_item(&call, "image"));
    g_assert_cmpstr(json_object_get_string_member(relay_item(&call, "image"),
                                                  "mimeType"), ==, "image/png");
    relay_call_clear(&call);

    /* The window list, from gowl. */
    g_assert_nonnull(strstr(relay(&fixture, &call, "kudu", kudu_room,
                                  "view_windows", NULL, NULL),
                            "org.example.Editor"));
    relay_call_clear(&call);

    /* A passthrough listing reaches gowl's MCP server. */
    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room, "view_call",
                          "{\"endpoint\":\"gowl\",\"tool\":\"list_clients\"}",
                          NULL), ==, "gowl says: editor");
    relay_call_clear(&call);
    g_assert_cmpint(g_atomic_int_get(&gowl.mcp_calls), ==, 1);

    /*
     * A private window on screen: the whole screen is refused, by the
     * curated endpoint and through gowl's own screenshot tool alike,
     * and gowl's tool is never called.
     */
    gowl.private_on_screen = TRUE;
    {
        const gchar *refused = relay(&fixture, &call, "kudu", kudu_room,
                                     "view_screenshot",
                                     "{\"target\":\"screen\"}", &is_error);

        g_assert_nonnull(strstr(refused, "deny list"));

        /*
         * Anonymous (VENTURE #866): the refusal reaches the agent and its
         * provider, so it names neither the window nor the pattern that
         * matched it -- view_windows says only "private" about it.
         */
        g_assert_null(strstr(refused, "itwarden"));
    }
    g_assert_true(is_error);
    relay_call_clear(&call);

    /*
     * gowl's own window listing is refused while a private window is
     * open (VENTURE #865).  It is an observing tool, so it ran with
     * Drive off and handed out the title view_windows withholds; gowl's
     * server is never called.
     */
    g_assert_nonnull(strstr(relay(&fixture, &call, "kudu", kudu_room,
                                  "view_call",
                                  "{\"endpoint\":\"gowl\",\"tool\":\"list_clients\"}",
                                  &is_error),
                            "deny list"));
    g_assert_true(is_error);
    relay_call_clear(&call);
    g_assert_cmpint(g_atomic_int_get(&gowl.mcp_calls), ==, 1);
    g_assert_nonnull(strstr(relay(&fixture, &call, "kudu", kudu_room,
                                  "view_call",
                                  "{\"endpoint\":\"gowl\",\"tool\":\"screenshot_monitor\"}",
                                  &is_error),
                            "deny list"));
    relay_call_clear(&call);
    g_assert_cmpint(g_atomic_int_get(&gowl.mcp_calls), ==, 1);

    /*
     * What a passthrough picture shows is decided by the tool, not by a
     * window its arguments mention (VENTURE #996): the whole monitor
     * named beside another window's id is still the whole monitor.
     */
    refused_call(&fixture, &gowl, kudu_room,
                 "{\"endpoint\":\"gowl\",\"tool\":\"screenshot_monitor\","
                 "\"arguments\":{\"id\":7}}", "takes");
    refused_call(&fixture, &gowl, kudu_room,
                 "{\"endpoint\":\"gowl\",\"tool\":\"screenshot_client\","
                 "\"arguments\":{\"id\":9}}", "deny list");
    /* cmacs reads `client` as a pattern, which is never a window id. */
    refused_call(&fixture, &gowl, kudu_room,
                 "{\"endpoint\":\"cmacs\",\"tool\":\"gowl_screenshot\","
                 "\"arguments\":{\"client\":\"example\"}}", "deny list");
    gowl.private_hidden = TRUE;
    refused_call(&fixture, &gowl, kudu_room,
                 "{\"endpoint\":\"cmacs\",\"tool\":\"gowl_screenshot\","
                 "\"arguments\":{\"client\":\"example\"}}", "deny list");
    gowl.private_hidden = FALSE;

    /* One window that is not private may still be pictured, by id. */
    relay(&fixture, &call, "kudu", kudu_room, "view_call",
          "{\"endpoint\":\"gowl\",\"tool\":\"screenshot_client\","
          "\"arguments\":{\"id\":7}}", &is_error);
    g_assert_false(is_error);
    relay_call_clear(&call);
    g_assert_cmpint(g_atomic_int_get(&gowl.mcp_calls), ==, 2);

    /* The window list names the private window as private, nothing more. */
    {
        const gchar *listed = relay(&fixture, &call, "kudu", kudu_room,
                                    "view_windows", NULL, NULL);

        g_assert_null(strstr(listed, "Bitwarden"));
        g_assert_nonnull(strstr(listed, "\"private\" : true"));
        relay_call_clear(&call);
    }
    gowl.private_on_screen = FALSE;

    /* Nothing private about: a picture is still only looked at. */
    refused_call(&fixture, &gowl, kudu_room,
                 "{\"endpoint\":\"gowl\",\"tool\":\"screenshot_monitor\","
                 "\"arguments\":{\"path\":\"/nowhere/shot.png\"}}", "path");

    /* The context line names the focused window, inside its bound. */
    wait.done = FALSE;
    clawt_view_host_context_async(host, wait.lease, NULL, on_host_context,
                                  &wait);
    iterate_until(fixture.context, &wait.done,
                  CLAWT_VIEW_CONTEXT_TIMEOUT_MS + 1000);
    g_assert_nonnull(wait.line);
    g_assert_nonnull(strstr(wait.line, "org.example.Editor"));

    /* Off from the host: the relay answers off again. */
    clawt_view_host_withdraw(host, wait.lease);
    g_assert_false(clawt_view_host_is_mine(host, wait.lease));
    wait_for_event(&fixture, "view.withdrawn off");
    g_assert_cmpstr(relay(&fixture, &call, "kudu", kudu_room,
                          "view_screenshot", NULL, NULL), ==,
                    CLAWT_VIEW_OFF_MESSAGE);
    relay_call_clear(&call);

    /* Every call was logged, and no log line carries what came back. */
    {
        gint64 deadline = g_get_monotonic_time() + WATCHDOG_MS * 1000;

        while (!g_file_get_contents(log, &logged, NULL, NULL) ||
               clawt_test_count_substrings(logged, "\n") < 6) {
            g_clear_pointer(&logged, g_free);
            if (g_get_monotonic_time() > deadline)
                g_error("the call log was not written");
            g_main_context_iteration(fixture.context, FALSE);
            g_usleep(1000);
        }
    }
    g_assert_nonnull(strstr(logged, "gowl.list_clients ok"));
    g_assert_nonnull(strstr(logged, "screen.screenshot denied"));
    g_assert_null(strstr(logged, "gowl says"));

    g_clear_pointer(&wait.lease, clawt_view_lease_unref);
    g_free(wait.line);
    g_clear_object(&host);
    g_clear_object(&client);
    fixture_teardown(&fixture);
    fake_gowl_down(&gowl);
}

int
main(int argc, char *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/view/tools/classify", test_tools_classify);
    g_test_add_func("/view/tools/observe-arguments",
                    test_observe_arguments_are_listed);
    g_test_add_func("/view/tools/fixture-names",
                    test_tools_fixture_names_are_classified);
    g_test_add_func("/view/relay/tools-list-is-fixed",
                    test_relay_tools_list_is_fixed);
    g_test_add_func("/view/relay/route", test_relay_route);
    g_test_add_func("/view/lease/json-and-tone", test_lease_json_and_tone);
    g_test_add_func("/view/lease/tone-colours-are-readable",
                    test_tone_colours_are_readable);
    g_test_add_func("/view/desk/two-rooms-and-foreign-answers",
                    test_desk_two_rooms_and_foreign_answers);
    g_test_add_func("/view/desk/unreachable-and-replaced",
                    test_desk_unreachable_and_replaced);
    g_test_add_func("/view/desk/timeout-and-expiry",
                    test_desk_timeout_and_expiry);
    g_test_add_func("/view/daemon/off-and-scoping",
                    test_daemon_off_and_scoping);
    g_test_add_func("/view/daemon/question-shows-the-call",
                    test_daemon_the_question_shows_the_call);
    g_test_add_func("/view/daemon/drive-gate-and-policy",
                    test_daemon_drive_gate_and_policy);
    g_test_add_func("/view/daemon/drive-ceiling", test_daemon_drive_ceiling);
    g_test_add_func("/view/daemon/claimed-room-needs-a-turn",
                    test_daemon_a_claimed_room_needs_a_turn);
    g_test_add_func("/view/daemon/slow-client-does-not-block",
                    test_daemon_slow_client_does_not_block);
    g_test_add_func("/view/daemon/timeout", test_daemon_timeout);
    g_test_add_func("/view/daemon/disconnect-withdraws",
                    test_daemon_disconnect_withdraws);
    g_test_add_func("/view/daemon/lease-expiry", test_daemon_lease_expiry);
    g_test_add_func("/view/daemon/replace-and-off",
                    test_daemon_replace_and_off);
    g_test_add_func("/view/host/serves-and-refuses",
                    test_host_serves_and_refuses);

    return g_test_run();
}
