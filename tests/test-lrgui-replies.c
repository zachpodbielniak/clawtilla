/*
 * test-lrgui-replies.c - The lrg client against a daemon that answers late
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every request this client makes is asynchronous, so between asking and
 * hearing the person goes on: another agent is clicked, an event redraws
 * the page, the dialog is still there.  What a reply does to the view is
 * then a different question from what the reply says, and
 * tests/test-lrgui-widgets.c, whose daemon is a socket that is not there,
 * never sees one arrive.
 *
 * Here the client talks to a real ClawtIpcServer in this process whose
 * answers a test writes, and can hold back until it has done what a person
 * would have.  No window, no daemon, no network.
 *
 * Built only with LRG_BACKEND=1 (it links libregnum).
 */

#include "clawt-lrg.h"
#include "clawt-test-util.h"

#include <string.h>

/* ── The daemon ───────────────────────────────────────────────────── */

typedef struct {
    gchar    *kind;
    JsonNode *payload;      /* nullable */
} Asked;

typedef struct {
    gchar           *kind;
    ClawtIpcPending *pending;
} Held;

typedef struct {
    ClawtIpcServer *server;
    ClawtEventBus  *bus;
    GPtrArray      *asked;      /* Asked, oldest first */
    GHashTable     *answers;    /* kind, or "kind subject" -> JSON or "!why" */
    GHashTable     *holding;    /* kinds whose reply waits for release() */
    GPtrArray      *held;       /* Held */
} Daemon;

static Daemon daemon_;
static ClawtLrgApp *app = NULL;
static gchar *scratch = NULL;

static void
asked_free(gpointer data)
{
    Asked *asked = data;

    g_free(asked->kind);
    g_clear_pointer(&asked->payload, json_node_unref);
    g_free(asked);
}

/* The one member a request is about, so two agents can answer differently. */
static const gchar *
subject_of(JsonObject *payload)
{
    static const gchar *const members[] = { "room", "agent", "target" };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(members); i++) {
        const gchar *value = clawt_ipc_payload_string(payload, members[i]);

        if (value != NULL)
            return value;
    }

    return "";
}

static JsonNode *
answer_for(JsonNode *request, const gchar *json)
{
    /* changed by somebody else since */
    if (json != NULL && json[0] == '?')
        return clawt_ipc_error_new(request, CLAWT_ERROR_CONFIG_CONFLICT,
                                   json + 1);

    if (json != NULL && json[0] == '!')
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   json + 1);

    return clawt_ipc_response_new(
        request, json_from_string(json != NULL ? json : "{}", NULL));
}

static JsonNode *
on_request(JsonNode *request, gpointer user_data)
{
    const gchar *kind = clawt_ipc_frame_get_kind(request);
    JsonObject *payload = clawt_ipc_frame_get_payload(request);
    g_autofree gchar *about = g_strconcat(kind, " ", subject_of(payload),
                                          NULL);
    const gchar *json;
    Asked *asked = g_new0(Asked, 1);

    (void)user_data;

    asked->kind = g_strdup(kind);

    if (payload != NULL) {
        asked->payload = json_node_new(JSON_NODE_OBJECT);
        json_node_set_object(asked->payload, payload);
    }

    g_ptr_array_add(daemon_.asked, asked);

    if (g_hash_table_contains(daemon_.holding, kind)) {
        Held *held = g_new0(Held, 1);

        held->kind = g_strdup(kind);
        held->pending = clawt_ipc_server_defer(daemon_.server, request);
        g_ptr_array_add(daemon_.held, held);
        return NULL;
    }

    json = g_hash_table_lookup(daemon_.answers, about);

    if (json == NULL)
        json = g_hash_table_lookup(daemon_.answers, kind);

    /* the room a history is for is the daemon's to say */
    if (json == NULL && g_strcmp0(kind, "room.history") == 0) {
        const gchar *room = subject_of(payload);
        g_autofree gchar *empty = g_strdup_printf(
            "{\"room\":\"%s%s\",\"read_upto\":\"\",\"messages\":[]}",
            strchr(room, ':') != NULL ? "" : "dm:user:", room);

        return answer_for(request, empty);
    }

    return answer_for(request, json);
}

/* What @key ("kind", or "kind subject") is answered with from now on. */
static void
answers(const gchar *key, const gchar *json)
{
    g_hash_table_insert(daemon_.answers, g_strdup(key), g_strdup(json));
}

static void
hold(const gchar *kind)
{
    g_hash_table_add(daemon_.holding, g_strdup(kind));
}

/* ── Pumping ──────────────────────────────────────────────────────── */

/*
 * Runs the loop until nothing has happened for a while.  The client and
 * the daemon share it, so a round trip is several iterations and no
 * single one says the last reply has been drawn.
 */
static void
settle(void)
{
    gint64 quiet = g_get_monotonic_time();
    gint64 end = quiet + 10 * G_USEC_PER_SEC;

    while (g_get_monotonic_time() - quiet < 30000 &&
           g_get_monotonic_time() < end) {
        if (g_main_context_iteration(NULL, FALSE))
            quiet = g_get_monotonic_time();
        else
            g_usleep(500);
    }
}

/* Runs the loop until @kind is waiting to be answered. */
static void
until_held(const gchar *kind)
{
    gint64 end = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    for (;;) {
        guint i;

        for (i = 0; i < daemon_.held->len; i++)
            if (g_strcmp0(((Held *)g_ptr_array_index(daemon_.held, i))->kind,
                          kind) == 0)
                return;

        if (g_get_monotonic_time() > end)
            g_error("the client never asked for %s", kind);

        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(500);
    }
}

/* Answers everything held for @kind with @json, and holds it no longer. */
static void
release(const gchar *kind, const gchar *json)
{
    guint i = 0;

    until_held(kind);
    g_hash_table_remove(daemon_.holding, kind);

    while (i < daemon_.held->len) {
        Held *held = g_ptr_array_index(daemon_.held, i);

        if (g_strcmp0(held->kind, kind) != 0) {
            i++;
            continue;
        }

        clawt_ipc_pending_respond(
            held->pending,
            answer_for(clawt_ipc_pending_get_request(held->pending), json));
        g_free(held->kind);
        g_free(held);
        g_ptr_array_remove_index(daemon_.held, i);
    }

    settle();
}

/* Publishes @event, which it takes, and waits for the window to have it. */
static void
publish(ClawtEvent *event)
{
    clawt_event_bus_publish(daemon_.bus, event);
    clawt_event_free(event);
    settle();
}

/* The last request of @kind, or NULL. */
static JsonObject *
last_asked(const gchar *kind)
{
    guint i;

    for (i = daemon_.asked->len; i > 0; i--) {
        Asked *asked = g_ptr_array_index(daemon_.asked, i - 1);

        if (g_strcmp0(asked->kind, kind) == 0)
            return asked->payload != NULL
                ? json_node_get_object(asked->payload) : NULL;
    }

    return NULL;
}

static guint
times_asked(const gchar *kind)
{
    guint n = 0;
    guint i;

    for (i = 0; i < daemon_.asked->len; i++)
        if (g_strcmp0(((Asked *)g_ptr_array_index(daemon_.asked, i))->kind,
                      kind) == 0)
            n++;

    return n;
}

/* ── Looking at the window ────────────────────────────────────────── */

typedef gboolean (*WidgetMatch)(LrgWidget *widget, gconstpointer data);

static LrgWidget *
find_in(LrgWidget *widget, WidgetMatch match, gconstpointer data)
{
    GList *l;

    if (widget == NULL || !lrg_widget_get_visible(widget))
        return NULL;

    if (match(widget, data))
        return widget;

    if (!LRG_IS_CONTAINER(widget))
        return NULL;

    for (l = lrg_container_get_children(LRG_CONTAINER(widget)); l != NULL;
         l = l->next) {
        LrgWidget *found = find_in(l->data, match, data);

        if (found != NULL)
            return found;
    }

    return NULL;
}

static gboolean
is_button(LrgWidget *widget, gconstpointer label)
{
    return LRG_IS_BUTTON(widget) &&
           g_strcmp0(lrg_button_get_text(LRG_BUTTON(widget)), label) == 0;
}

static gboolean
is_input(LrgWidget *widget, gconstpointer placeholder)
{
    return LRG_IS_TEXT_INPUT(widget) &&
           (placeholder == NULL ||
            g_strcmp0(lrg_text_input_get_placeholder(LRG_TEXT_INPUT(widget)),
                      placeholder) == 0);
}

static gboolean
is_switch(LrgWidget *widget, gconstpointer label)
{
    return LRG_IS_CHECKBOX(widget) &&
           g_strcmp0(lrg_checkbox_get_label(LRG_CHECKBOX(widget)), label) == 0;
}

static gboolean
is_editor(LrgWidget *widget, gconstpointer data)
{
    (void)data;
    return LRG_IS_TEXT_EDITOR(widget);
}

/* The page on screen, or the dialog over it. */
static LrgWidget *
front(void)
{
    LrgWidget *popup = lrg_canvas_get_top_popup(app->canvas);

    return popup != NULL ? popup
        : lrg_switcher_get_visible_child(LRG_SWITCHER(app->switcher));
}

static void
press(LrgWidget *within, const gchar *label)
{
    LrgWidget *button = find_in(within, is_button, label);

    if (button == NULL)
        g_error("there is no \"%s\" button", label);

    g_signal_emit_by_name(button, "clicked");
}

static void
lay_out(void)
{
    lrg_widget_set_size(LRG_WIDGET(app->canvas), 1280.0f, 800.0f);
    lrg_widget_set_size(app->backdrop, 1280.0f, 800.0f);
    lrg_widget_set_size(app->root, 1280.0f, 800.0f);
    lrg_widget_layout(LRG_WIDGET(app->canvas));
}

static gboolean
shows(const gchar *needle)
{
    g_autoptr(GPtrArray) texts = NULL;
    guint i;

    lay_out();
    texts = clawt_lrg_visible_texts(app->canvas);

    for (i = 0; i < texts->len; i++)
        if (strstr(g_ptr_array_index(texts, i), needle) != NULL)
            return TRUE;

    return FALSE;
}

/* What the window said last, in a toast. */
static gboolean
said(const gchar *needle)
{
    return app->last_toast != NULL && strstr(app->last_toast, needle) != NULL;
}

/* A second of frames: a closed dialog is let go once it has faded. */
static void
frames(void)
{
    guint i;

    for (i = 0; i < 60; i++) {
        lay_out();
        lrg_canvas_update(app->canvas, 1.0f / 60.0f);
    }

    settle();
}

static void
close_dialogs(void)
{
    while (lrg_canvas_get_popup_count(app->canvas) > 0)
        lrg_canvas_dismiss_popup(app->canvas,
                                 lrg_canvas_get_top_popup(app->canvas));

    frames();
}

/* ── Fixture ──────────────────────────────────────────────────────── */

static const gchar FLEET[] =
    "{\"agents\":["
    "{\"id\":\"ann\",\"name\":\"Ann\",\"state\":\"running\","
    " \"dm_room\":\"dm:user:ann\",\"caps\":\"interrupt\"},"
    "{\"id\":\"bob\",\"name\":\"Bob\",\"state\":\"running\","
    " \"dm_room\":\"dm:user:bob\",\"caps\":\"interrupt\"}]}";

/*
 * One app for the binary, as in the client (every page keeps its state in
 * a static), and one daemon.  Each test starts with nothing scripted, no
 * dialog, and Ann's chat open.
 */
static void
set_up(void)
{
    g_hash_table_remove_all(daemon_.answers);
    g_hash_table_remove_all(daemon_.holding);
    answers("agent.list", FLEET);
    answers("room.list", "{\"rooms\":[]}");
    answers("view.list", "{\"leases\":[]}");

    if (app == NULL) {
        g_autofree gchar *path = g_build_filename(scratch, "d.sock", NULL);
        g_autoptr(ClawtConnection) connection =
            clawt_connection_new_local("Test", path);
        g_autoptr(ClawtClient) client =
            clawt_connection_create_client(connection);

        app = clawt_lrg_app_new(client, connection);
        clawt_lrg_app_build(app);
        clawt_lrg_app_switch_connection(app, connection);
        settle();
        g_assert_true(clawt_client_is_connected(app->client));
    }

    close_dialogs();
    clawt_lrg_select_agent(app, "bob");
    settle();
    clawt_lrg_select_agent(app, "ann");
    clawt_lrg_show_page(app, CLAWT_PAGE_CHAT);
    settle();
    g_ptr_array_set_size(daemon_.asked, 0);
}

/* ── Dialogs ──────────────────────────────────────────────────────── */

/* A form whose own check refuses it is still there to correct. */
static void
test_a_refused_form_stays_up(void)
{
    set_up();
    clawt_lrg_show_page(app, CLAWT_PAGE_TASKS);
    settle();
    press(front(), "New task");
    g_assert_cmpuint(lrg_canvas_get_popup_count(app->canvas), ==, 1);

    press(front(), "Create");
    settle();
    g_assert_cmpuint(times_asked("task.create"), ==, 0);
    g_assert_cmpuint(lrg_canvas_get_popup_count(app->canvas), ==, 1);
}

/* A refusal keeps what was typed; a second press is not a second task. */
static void
test_a_form_waits_for_its_answer(void)
{
    LrgWidget *box;
    g_autofree gchar *typed = NULL;

    set_up();
    clawt_lrg_show_page(app, CLAWT_PAGE_TASKS);
    settle();
    press(front(), "New task");
    box = find_in(front(), is_editor, NULL);
    g_assert_nonnull(box);
    lrg_text_editor_set_text(LRG_TEXT_EDITOR(box), "count the invoices");

    hold("task.create");
    press(front(), "Create");
    until_held("task.create");
    press(front(), "Create");
    release("task.create", "!the repository does not exist");
    g_assert_cmpuint(times_asked("task.create"), ==, 1);
    g_assert_true(said("the repository does not exist"));
    g_assert_cmpuint(lrg_canvas_get_popup_count(app->canvas), ==, 1);
    typed = clawt_lrg_editor_text(box);
    g_assert_cmpstr(typed, ==, "count the invoices");

    press(front(), "Create");
    settle();
    g_assert_cmpuint(times_asked("task.create"), ==, 2);
    g_assert_cmpuint(lrg_canvas_get_popup_count(app->canvas), ==, 0);
}

/*
 * Everything a dialog held goes with it.  The chooser's content was never
 * let go of, and its struct was freed while the dialog still pointed at it.
 */
static void
test_the_routine_chooser_is_freed(void)
{
    LrgWidget *simple;
    LrgWidget *dialog;

    set_up();
    clawt_lrg_show_page(app, CLAWT_PAGE_ROUTINES);
    settle();
    press(front(), "New routine");
    dialog = front();
    simple = find_in(dialog, is_button, "Conditional");
    g_assert_nonnull(simple);
    g_object_add_weak_pointer(G_OBJECT(dialog), (gpointer *)&dialog);
    g_object_add_weak_pointer(G_OBJECT(simple), (gpointer *)&simple);

    close_dialogs();
    g_assert_null(dialog);
    g_assert_null(simple);
}

/* ── The chat ─────────────────────────────────────────────────────── */

static LrgTextEditor *
composer(void)
{
    LrgWidget *editor = find_in(
        lrg_switcher_get_visible_child(LRG_SWITCHER(app->switcher)),
        is_editor, NULL);

    g_assert_nonnull(editor);

    return LRG_TEXT_EDITOR(editor);
}

static gchar *
composed(void)
{
    return clawt_lrg_editor_text(LRG_WIDGET(composer()));
}

static void
say(const gchar *text)
{
    lrg_text_editor_set_text(composer(), text);
    press(front(), "Send");
}

static void
publish_message(const gchar *room, const gchar *id, const gchar *body)
{
    ClawtEvent *event = clawt_event_new("message", room);

    clawt_event_set_detail(event, "id", id);
    clawt_event_set_detail(event, "from", "ann");
    clawt_event_set_detail(event, "body", body);
    publish(event);
}

/* A skill expanded for Ann is Ann's, whoever is on screen by then. */
static void
test_a_skill_goes_to_the_agent_it_was_for(void)
{
    set_up();
    answers("skill.commands",
            "{\"commands\":[{\"command\":\"/tidy\",\"skill\":\"tidy\","
            "\"name\":\"tidy\",\"description\":\"Tidy up\"}]}");
    clawt_lrg_select_agent(app, "bob");
    settle();
    clawt_lrg_select_agent(app, "ann");
    settle();

    hold("skill.expand");
    say("/tidy the desk");
    until_held("skill.expand");
    clawt_lrg_select_agent(app, "bob");
    settle();
    release("skill.expand", "{\"text\":\"Tidy the desk, whole.\","
                            "\"prompt\":\"Tidy the desk, whole.\"}");

    if (times_asked("msg.send") > 0)
        g_assert_cmpstr(subject_of(last_asked("msg.send")), ==, "ann");
    else
        g_error("the expanded skill was never sent");

    g_assert_cmpstr(app->agent_id, ==, "bob");
}

/* A session made for Ann does not reload Bob's chat, and is said so. */
static void
test_a_session_made_elsewhere_leaves_the_chat(void)
{
    guint histories;

    set_up();
    hold("session.new");
    say("/session new plans");
    until_held("session.new");
    clawt_lrg_select_agent(app, "bob");
    settle();
    histories = times_asked("room.history");
    release("session.new", "{\"room\":\"dm:user:ann:s2\",\"sid\":\"s2\","
                           "\"name\":\"plans\"}");
    g_assert_cmpuint(times_asked("room.history"), ==, histories);
    g_assert_true(said("plans"));
    g_assert_cmpstr(app->agent_id, ==, "bob");
}

/* The reply to a send empties the box it was sent from, no other. */
static void
test_a_sent_reply_leaves_another_draft(void)
{
    g_autofree gchar *text = NULL;

    set_up();
    hold("msg.send");
    say("hello Ann");
    until_held("msg.send");
    clawt_lrg_select_agent(app, "bob");
    settle();
    lrg_text_editor_set_text(composer(), "half a line to Bob");
    release("msg.send", "{\"delivered\":true}");
    text = composed();
    g_assert_cmpstr(text, ==, "half a line to Bob");
}

/* The mark of where the unread messages start is there to be seen. */
static void
test_the_new_messages_rule_is_kept(void)
{
    set_up();
    clawt_lrg_select_agent(app, "bob");
    settle();
    answers("room.history ann",
            "{\"room\":\"dm:user:ann\",\"read_upto\":\"m1\",\"messages\":["
            "{\"id\":\"m1\",\"sender\":\"ann\",\"body\":\"one\",\"ts\":1000000},"
            "{\"id\":\"m2\",\"sender\":\"ann\",\"body\":\"two\",\"ts\":2000000}]}");
    clawt_lrg_select_agent(app, "ann");
    settle();
    g_assert_true(shows("two"));
    g_assert_true(shows("New messages"));
}

/* A message that lands between the history's replies is still drawn. */
static void
test_a_message_during_a_load_stays(void)
{
    set_up();
    clawt_lrg_select_agent(app, "bob");
    settle();
    hold("room.steps");
    clawt_lrg_select_agent(app, "ann");
    until_held("room.steps");
    publish_message("dm:user:ann", "m9", "landed in between");
    release("room.steps", "{\"steps\":[]}");
    g_assert_true(shows("landed in between"));
}

/*
 * A message written in $EDITOR for Ann is Ann's, though Bob is on screen
 * by the time the editor closes.
 */
static void
test_an_editor_message_goes_where_it_began(void)
{
    g_autofree gchar *script = g_build_filename(scratch, "editor.sh", NULL);
    g_autofree gchar *go = g_build_filename(scratch, "go", NULL);
    g_autofree gchar *body = NULL;
    g_autofree gchar *bobs = NULL;
    g_autofree gchar *anns = NULL;
    gint64 end;

    body = g_strdup_printf("#!/bin/sh\nn=0\n"
                           "while [ ! -e '%s' ] && [ $n -lt 200 ]\n"
                           "do sleep 0.05; n=$((n + 1)); done\n"
                           "printf 'written for Ann' > \"$1\"\n", go);
    g_assert_true(g_file_set_contents(script, body, -1, NULL));
    g_assert_cmpint(g_chmod(script, 0700), ==, 0);
    g_setenv("VISUAL", script, TRUE);
    g_setenv("EDITOR", script, TRUE);

    set_up();
    say("/compose");
    clawt_lrg_select_agent(app, "bob");
    settle();
    lrg_text_editor_set_text(composer(), "to Bob");
    g_assert_true(g_file_set_contents(go, "", 0, NULL));

    end = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    while (!said("message box") && g_get_monotonic_time() < end)
        settle();

    g_assert_true(said("ann"));

    bobs = composed();
    g_assert_cmpstr(bobs, ==, "to Bob");
    clawt_lrg_select_agent(app, "ann");
    settle();
    anns = composed();
    g_assert_cmpstr(anns, ==, "written for Ann");
    lrg_text_editor_set_text(composer(), "");
}

/* What was being typed is kept when the window goes to another daemon. */
static void
test_a_draft_survives_a_switch(void)
{
    g_autofree gchar *path = g_build_filename(scratch, "d.sock", NULL);
    g_autoptr(ClawtConnection) connection = NULL;
    g_autofree gchar *text = NULL;

    set_up();
    lrg_text_editor_set_text(composer(), "not finished");
    connection = clawt_connection_copy(app->connection);
    clawt_lrg_app_switch_connection(app, connection);
    settle();
    clawt_lrg_select_agent(app, "ann");
    settle();
    text = composed();
    g_assert_cmpstr(text, ==, "not finished");
    lrg_text_editor_set_text(composer(), "");
}

/* ── Pages an event reads again ───────────────────────────────────── */

/* The input holding @text, on the page on screen. */
static gboolean
holds_text(LrgWidget *widget, gconstpointer text)
{
    return LRG_IS_TEXT_INPUT(widget) &&
           g_strcmp0(lrg_text_input_get_text(LRG_TEXT_INPUT(widget)),
                     text) == 0;
}

static const gchar ANSWER_BOX[] = "\"neither, do X\" is a perfectly good answer";

/* What a card masks is one press away, on that card alone (#1034). */
static void
test_a_masked_card_can_be_seen(void)
{
    set_up();
    answers("decision.list",
            "{\"decisions\":[{\"id\":\"d1\",\"agent\":\"ann\","
            "\"question\":\"Ship it?\",\"options\":[\"yes\",\"no\"],"
            "\"state\":\"open\",\"asked_at\":1}]}");
    clawt_lrg_show_page(app, CLAWT_PAGE_DECISIONS);
    settle();
    g_assert_false(shows(CLAWT_DECISION_REVEAL_LABEL));

    answers("decision.list",
            "{\"decisions\":[{\"id\":\"policy-1\",\"agent\":\"ann\","
            "\"question\":\"Bash curl -u bob:[REDACTED] h\",\"masked\":true,"
            "\"options\":[\"approve\",\"deny\"],"
            "\"state\":\"open\",\"asked_at\":1}]}");
    publish(clawt_event_new("decision.asked", "policy-1"));
    g_assert_true(shows(CLAWT_DECISION_REVEAL_LABEL));
    g_assert_false(shows("hunter2x"));

    answers("decision.reveal", "{\"text\":\"Bash curl -u bob:hunter2x h\"}");
    press(front(), CLAWT_DECISION_REVEAL_LABEL);
    settle();
    g_assert_true(shows("hunter2x"));
}

static void
test_a_typed_answer_survives_an_event(void)
{
    LrgWidget *box;

    set_up();
    answers("decision.list",
            "{\"decisions\":[{\"id\":\"d1\",\"agent\":\"ann\","
            "\"question\":\"Ship it?\",\"options\":[\"yes\",\"no\"],"
            "\"state\":\"open\",\"asked_at\":1}]}");
    clawt_lrg_show_page(app, CLAWT_PAGE_DECISIONS);
    settle();
    box = find_in(front(), is_input, ANSWER_BOX);
    g_assert_nonnull(box);
    lrg_text_input_set_text(LRG_TEXT_INPUT(box), "after lunch");
    lrg_canvas_set_focused_widget(app->canvas, box);

    answers("decision.list",
            "{\"decisions\":[{\"id\":\"d2\",\"agent\":\"bob\","
            "\"question\":\"Which one?\",\"options\":[\"a\",\"b\"],"
            "\"state\":\"open\",\"asked_at\":2},"
            "{\"id\":\"d1\",\"agent\":\"ann\","
            "\"question\":\"Ship it?\",\"options\":[\"yes\",\"no\"],"
            "\"state\":\"open\",\"asked_at\":1}]}");
    publish(clawt_event_new("decision.asked", "d2"));
    g_assert_true(shows("Which one?"));
    box = find_in(front(), holds_text, "after lunch");
    g_assert_nonnull(box);
    g_assert_true(lrg_canvas_get_focused_widget(app->canvas) == box);
}

/* The board's agent filter, by an id only it offers beside "". */
static gboolean
offers_bob(LrgWidget *widget, gconstpointer data)
{
    guint i;

    (void)data;

    if (!LRG_IS_COMBO_BOX(widget))
        return FALSE;

    for (i = 0; i < lrg_combo_box_get_n_items(LRG_COMBO_BOX(widget)); i++)
        if (g_strcmp0(lrg_combo_box_get_item_text(LRG_COMBO_BOX(widget), i),
                      "Bob") == 0)
            return TRUE;

    return FALSE;
}

/* The agent the board is filtered on outlives the list it came from. */
static void
test_a_board_filter_survives_a_new_agent(void)
{
    LrgWidget *combo;

    set_up();
    clawt_lrg_show_page(app, CLAWT_PAGE_TASKS);
    clawt_lrg_tasks_show_board(app, NULL);
    settle();
    combo = find_in(front(), offers_bob, NULL);
    g_assert_nonnull(combo);
    lrg_combo_box_set_selected(LRG_COMBO_BOX(combo), 2);
    g_assert_cmpstr(clawt_lrg_combo_id(combo), ==, "bob");
    settle();

    publish(clawt_event_new("agent.created", "cyd"));
    publish(clawt_event_new("task.changed", "task-1"));
    combo = find_in(front(), offers_bob, NULL);
    g_assert_nonnull(combo);
    g_assert_cmpstr(clawt_lrg_combo_id(combo), ==, "bob");
}

/* The switch and the combo of "Problems to look at" keep a choice. */
static gboolean
is_report_switch(LrgWidget *widget, gconstpointer data)
{
    (void)data;
    return LRG_IS_CHECKBOX(widget) &&
           g_strcmp0(lrg_checkbox_get_label(LRG_CHECKBOX(widget)),
                     "Report broken runs") == 0;
}

static void
test_an_unsaved_switch_survives_an_event(void)
{
    LrgWidget *toggle;

    set_up();
    answers("incident.list",
            "{\"enabled\":true,\"to\":\"lead\",\"incidents\":[]}");
    clawt_lrg_show_page(app, CLAWT_PAGE_TASKS);
    settle();
    toggle = find_in(front(), is_report_switch, NULL);
    g_assert_nonnull(toggle);
    g_assert_true(clawt_lrg_switch_active(toggle));
    lrg_checkbox_set_checked(LRG_CHECKBOX(toggle), FALSE);

    publish(clawt_event_new("task.changed", "task-1"));
    toggle = find_in(front(), is_report_switch, NULL);
    g_assert_nonnull(toggle);
    g_assert_false(clawt_lrg_switch_active(toggle));
}

/* ── Settings ─────────────────────────────────────────────────────── */

static void
open_settings(const gchar *id)
{
    clawt_lrg_open_settings(app, id);
    settle();
}

/* The rules a federation.rules request carried last, or NULL. */
static JsonArray *
rules_written(void)
{
    JsonArray *found = NULL;
    guint i;

    for (i = 0; i < daemon_.asked->len; i++) {
        Asked *asked = g_ptr_array_index(daemon_.asked, i);
        JsonObject *payload = asked->payload != NULL
            ? json_node_get_object(asked->payload) : NULL;

        if (g_strcmp0(asked->kind, "federation.rules") == 0 &&
            payload != NULL && json_object_has_member(payload, "rules"))
            found = json_object_get_array_member(payload, "rules");
    }

    return found;
}

static void
test_an_unsaved_number_survives_a_save(void)
{
    LrgWidget *chain;

    set_up();
    answers("orchestration.get",
            "{\"ack_check_model\":\"\",\"tree_message_budget\":40,"
            "\"rooms\":[{\"id\":\"desk\",\"name\":\"desk\",\"max_chain\":7}]}");
    answers("orchestration.set", "!not today");
    open_settings("orchestration");
    chain = find_in(front(), holds_text, "7");
    g_assert_nonnull(chain);
    lrg_text_input_set_text(LRG_TEXT_INPUT(chain), "9");
    lrg_text_input_set_text(
        LRG_TEXT_INPUT(find_in(front(), holds_text, "40")), "41");

    /* the budget is refused, and everything on the page is read back */
    press(front(), "Save");
    settle();
    g_assert_cmpuint(times_asked("orchestration.set"), ==, 1);
    g_assert_nonnull(find_in(front(), holds_text, "41"));
    g_assert_nonnull(find_in(front(), holds_text, "9"));

    /* a value nobody touched is the daemon's to change */
    answers("orchestration.get",
            "{\"ack_check_model\":\"\",\"tree_message_budget\":41,"
            "\"rooms\":[{\"id\":\"desk\",\"name\":\"desk\",\"max_chain\":9}]}");
    press(front(), "Save");
    settle();
    answers("orchestration.get",
            "{\"ack_check_model\":\"\",\"tree_message_budget\":50,"
            "\"rooms\":[{\"id\":\"desk\",\"name\":\"desk\",\"max_chain\":2}]}");
    press(front(), "Save");
    settle();
    g_assert_nonnull(find_in(front(), holds_text, "50"));
    g_assert_nonnull(find_in(front(), holds_text, "2"));
}

static void
test_an_unsaved_threshold_survives_an_event(void)
{
    set_up();
    answers("connector.list",
            "{\"connectors\":[],\"directory_min_tools\":40,"
            "\"directory_min_chars\":123456,\"max_result_bytes\":777}");
    open_settings("connectors");
    lrg_text_input_set_text(
        LRG_TEXT_INPUT(find_in(front(), holds_text, "123456")), "200000");
    publish(clawt_event_new("broker.changed", "broker"));
    g_assert_nonnull(find_in(front(), holds_text, "200000"));
    g_assert_nonnull(find_in(front(), holds_text, "777"));
}

/* Adding a rule never writes the list from a read that failed. */
static void
test_a_rule_is_added_to_the_rules_there_are(void)
{
    LrgWidget *entry;
    JsonArray *sent;

    set_up();
    answers("federation.status", "{\"enabled\":true,\"fleets\":[]}");
    answers("federation.rules", "!the daemon is busy");
    open_settings("federation");
    g_assert_false(shows("No rules"));
    entry = find_in(front(), is_input, "SELECTOR: field=value; field=value");
    g_assert_nonnull(entry);
    lrg_text_input_set_text(LRG_TEXT_INPUT(entry), "*: reach=none");
    g_ptr_array_set_size(daemon_.asked, 0);
    press(front(), "Add rule");
    settle();

    /* it asked what there is, was not told, and wrote nothing */
    g_assert_cmpuint(times_asked("federation.rules"), >, 0);
    g_assert_null(rules_written());

    answers("federation.rules", "{\"rules\":[\"tag:a: reach=listed\"]}");
    press(front(), "Add rule");
    settle();
    sent = rules_written();
    g_assert_nonnull(sent);
    g_assert_cmpuint(json_array_get_length(sent), ==, 2);
    g_assert_cmpstr(json_array_get_string_element(sent, 0), ==,
                    "tag:a: reach=listed");
    g_assert_cmpstr(json_array_get_string_element(sent, 1), ==,
                    "*: reach=none");

    press(front(), "Remove");
    settle();
    g_assert_cmpuint(json_array_get_length(rules_written()), ==, 0);

    /* one that is gone already is said to be, and nothing is written */
    answers("federation.rules", "{\"rules\":[\"tag:z: reach=all\"]}");
    g_ptr_array_set_size(daemon_.asked, 0);
    press(front(), "Remove");
    settle();
    g_assert_null(rules_written());
}

/* What a task is held for, and whom one waits on: a list, and a name. */
static void
test_a_task_says_what_it_waits_for(void)
{
    set_up();
    answers("task.list",
            "{\"tasks\":["
            "{\"id\":\"t1\",\"title\":\"One\",\"state\":\"pending\","
            "\"assignee\":\"ann\",\"after\":[\"t0\"],\"waiting_on\":[\"t0\"]},"
            "{\"id\":\"t2\",\"title\":\"Two\",\"state\":\"blocked\","
            "\"assignee\":\"ann\",\"waiting_on\":\"operator\","
            "\"question\":\"red <or> blue?\"}]}");
    clawt_lrg_show_page(app, CLAWT_PAGE_TASKS);
    settle();
    /* the view is kept, and another test may have left the board */
    press(front(), "List");
    settle();
    g_assert_true(shows("waiting for t0 to complete"));
    g_assert_true(shows("waiting on operator: red"));
}

/* Skips the first *@data of the Remove buttons. */
static gboolean
is_nth_remove(LrgWidget *widget, gconstpointer data)
{
    return is_button(widget, "Remove") && (*(guint *)data)-- == 0;
}

/* The second of two rules that read alike, removed from its own row. */
static void
test_the_rule_pressed_is_the_rule_removed(void)
{
    LrgWidget *third;
    JsonArray *sent;
    guint skip = 2;

    set_up();
    answers("federation.status", "{\"enabled\":true,\"fleets\":[]}");
    answers("federation.rules",
            "{\"rules\":[\"*: message=deny\",\"fleet:lab: message=allow\","
            "\"*: message=deny\"]}");
    open_settings("federation");
    third = find_in(front(), is_nth_remove, &skip);
    g_assert_nonnull(third);
    g_signal_emit_by_name(third, "clicked");
    settle();
    sent = rules_written();
    g_assert_nonnull(sent);
    g_assert_cmpuint(json_array_get_length(sent), ==, 2);
    g_assert_cmpstr(json_array_get_string_element(sent, 0), ==,
                    "*: message=deny");
    g_assert_cmpstr(json_array_get_string_element(sent, 1), ==,
                    "fleet:lab: message=allow");
}

/* A create form stays up until it is answered, and is one request. */
static void
test_a_project_is_created_once(void)
{
    set_up();
    answers("project.list", "{\"projects\":[]}");
    open_settings("projects");
    press(front(), "Add a project");
    lrg_text_input_set_text(
        LRG_TEXT_INPUT(find_in(front(), is_input, "website")), "books");

    hold("project.create");
    press(front(), "Create");
    until_held("project.create");
    press(front(), "Create");
    release("project.create", "!no such luck");
    g_assert_cmpuint(times_asked("project.create"), ==, 1);
    g_assert_nonnull(find_in(front(), holds_text, "books"));
}

/* Add pressed again before the first one is answered. */
static void
test_a_rule_is_added_once(void)
{
    guint writes = 0;
    guint i;

    set_up();
    answers("federation.status", "{\"enabled\":true,\"fleets\":[]}");
    answers("federation.rules", "{\"rules\":[]}");
    open_settings("federation");
    lrg_text_input_set_text(
        LRG_TEXT_INPUT(find_in(front(), is_input,
                               "SELECTOR: field=value; field=value")),
        "*: reach=none");
    g_ptr_array_set_size(daemon_.asked, 0);
    press(front(), "Add rule");

    while (rules_written() == NULL)
        g_main_context_iteration(NULL, TRUE);

    press(front(), "Add rule");
    settle();

    for (i = 0; i < daemon_.asked->len; i++) {
        Asked *asked = g_ptr_array_index(daemon_.asked, i);

        if (asked->payload != NULL &&
            json_object_has_member(json_node_get_object(asked->payload),
                                   "rules"))
            writes++;
    }

    g_assert_cmpuint(writes, ==, 1);

    /* and the page is not left refusing the next one */
    g_ptr_array_set_size(daemon_.asked, 0);
    lrg_text_input_set_text(
        LRG_TEXT_INPUT(find_in(front(), is_input,
                               "SELECTOR: field=value; field=value")),
        "*: reach=listed");
    press(front(), "Add rule");
    settle();
    g_assert_nonnull(rules_written());
}

/*
 * The refusal to write over a broken file says to correct it and try
 * again.  Trying again must not write the list the page read while the
 * file was broken.
 */
static void
test_a_corrected_connections_file_is_kept(void)
{
    g_autofree gchar *path = clawt_connection_list_default_path();
    g_autofree gchar *dir = g_path_get_dirname(path);
    g_autoptr(GPtrArray) saved = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *port = g_strdup_printf("%d", CLAWT_DEFAULT_TCP_PORT);
    LrgWidget *card;

    /* never the file of whoever runs this */
    g_assert_true(g_str_has_prefix(path, scratch));
    set_up();
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_file_set_contents(path, "connections: [ {name: desk", -1, &error);
    g_assert_no_error(error);
    open_settings("connections");

    /* the card with the token box, past the pairing one above it */
    card = find_in(front(), is_input, "Token");
    g_assert_nonnull(card);
    lrg_text_input_set_text(LRG_TEXT_INPUT(card), "fake");

    while (find_in(card, is_input, "workstation") == NULL)
        card = LRG_WIDGET(lrg_widget_get_parent(card));

    /* nothing listens on port 1 of this machine, and nothing leaves it */
    lrg_text_input_set_text(
        LRG_TEXT_INPUT(find_in(card, is_input, "workstation")), "attic");
    lrg_text_input_set_text(
        LRG_TEXT_INPUT(find_in(card, is_input, "100.64.0.7 or a name")),
        "127.0.0.1");
    lrg_text_input_set_text(LRG_TEXT_INPUT(find_in(card, holds_text, port)),
                            "1");
    press(card, "Save");
    settle();
    g_assert_true(said("could not be read"));

    g_file_set_contents(path,
                        "connections:\n  - name: desk\n"
                        "    host: 127.0.0.1\n    port: 1\n"
                        "    token: fake-too\n", -1, &error);
    g_assert_no_error(error);
    press(card, "Save");
    settle();

    saved = clawt_connection_list_load(NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(clawt_connection_list_find(saved, "attic"));
    g_assert_nonnull(clawt_connection_list_find(saved, "desk"));
    g_unlink(path);
}

/* The sidebar's Delete offers what the inspector's does. */
static void
test_deleting_offers_the_distrobox(void)
{
    set_up();
    answers("agent.list",
            "{\"agents\":[{\"id\":\"ann\",\"name\":\"Ann\","
            "\"state\":\"stopped\",\"dm_room\":\"dm:user:ann\","
            "\"computer\":\"distrobox\"}]}");
    clawt_lrg_refresh_fleet(app);

    /* the shell gathers list reads up on a timer */
    while (times_asked("agent.list") == 0)
        g_main_context_iteration(NULL, TRUE);

    settle();
    clawt_lrg_agent_action(app, "ann", "delete");
    press(front(), "Delete");

    /* the first question closed under the second, and left it standing */
    g_assert_nonnull(find_in(front(), is_switch,
                             "Also delete its distrobox, clawt-ann"));
    g_assert_cmpuint(lrg_canvas_get_popup_count(app->canvas), ==, 1);
    press(front(), "Delete it for good");
    settle();
    g_assert_cmpuint(times_asked("agent.remove"), ==, 1);
}

/*
 * A webhook's secret is shown once, over the editor its reply closes.  It
 * was closed along with it, before anybody could have read it.
 */
static void
test_a_new_secret_is_left_on_screen(void)
{
    set_up();
    answers("trigger.list", "{\"triggers\":[]}");
    answers("trigger.add",
            "{\"id\":\"push-review\",\"secret\":\"fake-secret\","
            "\"secret_shown_once\":true}");
    clawt_lrg_show_page(app, CLAWT_PAGE_TRIGGERS);
    settle();
    press(front(), "New trigger");
    lrg_text_input_set_text(
        LRG_TEXT_INPUT(find_in(front(), is_input, "push-review")),
        "push-review");
    lrg_text_editor_set_text(
        LRG_TEXT_EDITOR(find_in(front(), is_editor, NULL)), "Review it");
    press(front(), "Create");
    settle();

    g_assert_cmpuint(times_asked("trigger.add"), ==, 1);
    g_assert_cmpuint(lrg_canvas_get_popup_count(app->canvas), ==, 1);
    g_assert_nonnull(find_in(front(), is_button, "Copy"));
    frames();
}

/* ── Another daemon ───────────────────────────────────────────────── */

/* The conversations of the fleet before are not the next one's. */
static void
test_the_flow_page_forgets_the_last_fleet(void)
{
    g_autoptr(ClawtConnection) connection = NULL;

    set_up();
    answers("room.list",
            "{\"rooms\":[{\"id\":\"dm:ann:bob\",\"name\":\"dm:ann:bob\","
            "\"members\":[\"ann\",\"bob\"],\"messages\":2,"
            "\"last_at\":1000000}]}");
    answers("room.history dm:ann:bob",
            "{\"room\":\"dm:ann:bob\",\"messages\":["
            "{\"id\":\"f1\",\"sender\":\"ann\",\"body\":\"the old fleet's "
            "business\",\"ts\":1000000}]}");
    clawt_lrg_flow_open(app, "dm:ann:bob");
    settle();
    g_assert_true(shows("the old fleet's business"));
    g_assert_true(shows("said 1"));

    connection = clawt_connection_copy(app->connection);
    answers("room.history dm:ann:bob",
            "{\"room\":\"dm:ann:bob\",\"messages\":[]}");
    clawt_lrg_app_switch_connection(app, connection);
    settle();
    g_ptr_array_set_size(daemon_.asked, 0);
    clawt_lrg_show_page(app, CLAWT_PAGE_FLOW);
    settle();
    g_assert_false(shows("the old fleet's business"));
    g_assert_false(shows("said 1"));
    g_assert_cmpuint(times_asked("room.history"), >, 0);
}

#ifdef CLAWT_HAVE_OFFICE
/* The drawn office asks the daemon the window is on. */
static void
test_the_office_follows_the_switch(void)
{
    g_autoptr(ClawtConnection) connection = NULL;

    set_up();
    clawt_lrg_show_page(app, CLAWT_PAGE_OFFICE);
    settle();
    connection = clawt_connection_copy(app->connection);
    clawt_lrg_app_switch_connection(app, connection);
    settle();
    g_ptr_array_set_size(daemon_.asked, 0);
    clawt_lrg_show_page(app, CLAWT_PAGE_OFFICE);
    settle();
    g_assert_cmpuint(times_asked("office.world"), >, 0);
}
#endif

/* ── What a late or refused reply may touch ───────────────────────── */

/* The same daemon under a new connection, as the switcher makes one. */
static void
switch_daemon(void)
{
    g_autoptr(ClawtConnection) connection =
        clawt_connection_copy(app->connection);

    clawt_lrg_app_switch_connection(app, connection);
    settle();
}

/* A picture belongs to one daemon's agent, not to whoever has its id. */
static void
test_a_picture_is_asked_of_each_daemon(void)
{
    LrgWidget *avatar;

    set_up();
    answers("agent.avatar", "{}");
    avatar = clawt_lrg_avatar(app, "Pia", "pia", TRUE, NULL, 32.0f, FALSE);
    g_object_ref_sink(avatar);
    g_object_unref(avatar);
    settle();
    g_assert_cmpuint(times_asked("agent.avatar"), ==, 1);

    /* one that did not come is not asked for on every redraw */
    avatar = clawt_lrg_avatar(app, "Pia", "pia", TRUE, NULL, 32.0f, FALSE);
    g_object_unref(avatar);
    settle();
    g_assert_cmpuint(times_asked("agent.avatar"), ==, 1);

    switch_daemon();
    avatar = clawt_lrg_avatar(app, "Pia", "pia", TRUE, NULL, 32.0f, FALSE);
    g_object_unref(avatar);
    settle();
    g_assert_cmpuint(times_asked("agent.avatar"), ==, 2);
}

/* A message waiting for its file is not sent to the next daemon. */
static void
test_a_send_does_not_follow_the_switch(void)
{
    set_up();
    clawt_lrg_chat_debug_attach(app, "a.txt", "contents");
    hold("attachment.put");
    say("read this");
    until_held("attachment.put");
    switch_daemon();
    release("attachment.put", "!gone");
    g_assert_cmpuint(times_asked("msg.send"), ==, 0);
    g_assert_true(said("Not sent to ann"));

    /* and does not hold up what is said there */
    clawt_lrg_select_agent(app, "bob");
    settle();
    say("hello Bob");
    settle();
    g_assert_cmpuint(times_asked("msg.send"), ==, 1);
    g_assert_cmpstr(subject_of(last_asked("msg.send")), ==, "bob");
    clawt_lrg_select_agent(app, "ann");
    settle();
    lrg_text_editor_set_text(composer(), "");
}

/* A board that cannot be had says so in place of the one before. */
static void
test_a_refused_board_replaces_the_last(void)
{
    LrgWidget *combo;

    set_up();
    clawt_lrg_show_page(app, CLAWT_PAGE_TASKS);
    clawt_lrg_tasks_show_board(app, NULL);
    settle();
    combo = find_in(front(), offers_bob, NULL);
    /* the filter is kept, and another test may have left it on Bob */
    lrg_combo_box_set_selected(LRG_COMBO_BOX(combo), 0);
    settle();
    press(front(), "Timeline");
    settle();
    answers("task.board", "!the board is shut");
    lrg_combo_box_set_selected(LRG_COMBO_BOX(combo), 2);
    settle();
    g_assert_true(shows("the board is shut"));
    lrg_combo_box_set_selected(LRG_COMBO_BOX(combo), 0);
    settle();
    g_assert_false(shows("the board is shut"));
    g_assert_true(shows("Pick an agent"));
    press(front(), "Board");
    settle();
}

/* The button of an answer the daemon refused can be pressed again. */
static void
test_a_refused_verification_can_be_answered(void)
{
    g_autoptr(JsonNode) card = json_from_string(
        "[{\"id\":\"mxv-1\",\"agent\":\"ann\","
        "\"kind\":\"matrix_verification\",\"question\":\"q\","
        "\"options\":[\"Match\",\"Cancel\"],\"verification\":{"
        "\"id\":\"flow-1\",\"state\":\"sas\",\"other_user\":\"@x:y\","
        "\"other_device\":\"DEV\",\"we_started\":true,"
        "\"emoji\":[{\"symbol\":\"D\",\"name\":\"Dog\"}],"
        "\"decimals\":[1234,5678,9012]}}]", NULL);
    LrgWidget *match;

    set_up();
    answers("decision.answer", "!the homeserver did not answer");
    clawt_lrg_verify_prompt_take_list(app, json_node_get_array(card));
    match = find_in(front(), is_button, "Match");
    g_assert_nonnull(match);
    press(front(), "Match");
    g_assert_false(lrg_widget_get_enabled(match));
    settle();
    g_assert_true(said("the homeserver did not answer"));
    g_assert_true(lrg_widget_get_enabled(match));
    clawt_lrg_verify_prompt_take_settled(app, "mxv-1", "cancelled");
    settle();
}

/* A count nobody answered for is not a count of none. */
static void
test_the_decisions_badge_survives_a_refusal(void)
{
    set_up();
    answers("decision.list",
            "{\"decisions\":[{\"id\":\"d1\",\"agent\":\"ann\","
            "\"question\":\"Ship it?\",\"options\":[\"yes\"],"
            "\"state\":\"open\",\"asked_at\":1}]}");
    clawt_lrg_refresh_fleet(app);
    settle();
    g_assert_cmpuint(app->decisions_open, ==, 1);
    answers("decision.list", "!busy");
    g_ptr_array_set_size(daemon_.asked, 0);
    clawt_lrg_refresh_fleet(app);
    settle();
    g_assert_cmpuint(times_asked("decision.list"), >, 0);
    g_assert_cmpuint(app->decisions_open, ==, 1);
    answers("decision.list", "{\"decisions\":[]}");
    clawt_lrg_refresh_fleet(app);
    settle();
}

/* A remote conversation opens only for somebody still waiting for it. */
static void
test_a_late_remote_open_stays_behind(void)
{
    set_up();
    hold("federation.open");
    clawt_lrg_open_remote(app, "ada@away");
    until_held("federation.open");
    clawt_lrg_select_agent(app, "bob");
    settle();
    release("federation.open", "{\"room\":\"fed:away:user:ada\"}");
    g_assert_cmpstr(app->agent_id, ==, "bob");
    g_assert_cmpstr(app->room_id, !=, "fed:away:user:ada");

    answers("federation.open", "{\"room\":\"fed:away:user:ada\"}");
    clawt_lrg_open_remote(app, "ada@away");
    settle();
    g_assert_cmpstr(app->room_id, ==, "fed:away:user:ada");
}

static const gchar MACHINES[] =
    "{\"agents\":["
    "{\"id\":\"ann\",\"name\":\"Ann\",\"state\":\"running\","
    " \"computer\":\"host\",\"caps\":\"computer\"},"
    "{\"id\":\"bob\",\"name\":\"Bob\",\"state\":\"running\","
    " \"computer\":\"host\",\"caps\":\"computer\"}]}";

/* The one read-only editor of the Computer page's console. */
static gchar *
console_text(void)
{
    LrgWidget *terminal = find_in(
        lrg_switcher_get_visible_child(LRG_SWITCHER(app->switcher)),
        is_editor, NULL);

    g_assert_nonnull(terminal);
    return clawt_lrg_editor_text(terminal);
}

/* Each agent's console holds what was run there, whoever is on screen. */
static void
test_a_command_prints_in_its_own_console(void)
{
    LrgWidget *run;
    LrgWidget *entry;
    g_autofree gchar *bobs = NULL;
    g_autofree gchar *anns = NULL;

    set_up();
    answers("agent.list", MACHINES);
    publish(clawt_event_new("agent.changed", "ann"));
    clawt_lrg_show_page(app, CLAWT_PAGE_COMPUTER);
    settle();
    run = find_in(app->root, is_button, "Run");
    g_assert_nonnull(run);
    entry = find_in(LRG_WIDGET(lrg_widget_get_parent(run)), is_input, NULL);
    g_assert_nonnull(entry);
    lrg_text_input_set_text(LRG_TEXT_INPUT(entry), "uptime");
    hold("computer.exec");
    g_signal_emit_by_name(run, "clicked");
    until_held("computer.exec");
    clawt_lrg_select_agent(app, "bob");
    clawt_lrg_show_page(app, CLAWT_PAGE_COMPUTER);
    settle();
    release("computer.exec", "!it is Ann's error");
    bobs = console_text();
    g_assert_cmpstr(bobs, ==, "");
    clawt_lrg_select_agent(app, "ann");
    clawt_lrg_show_page(app, CLAWT_PAGE_COMPUTER);
    settle();
    anns = console_text();
    g_assert_nonnull(strstr(anns, "$ uptime"));
    g_assert_nonnull(strstr(anns, "it is Ann's error"));
}

static gboolean
offers_item(LrgWidget *widget, gconstpointer text)
{
    guint i;

    if (!LRG_IS_COMBO_BOX(widget))
        return FALSE;

    for (i = 0; i < lrg_combo_box_get_n_items(LRG_COMBO_BOX(widget)); i++)
        if (g_strcmp0(lrg_combo_box_get_item_text(LRG_COMBO_BOX(widget), i),
                      text) == 0)
            return TRUE;

    return FALSE;
}

/* A provider picked before the list of them arrived stays picked. */
static void
test_a_choice_survives_its_list(void)
{
    static const gchar LIST[] =
        "{\"providers\":[{\"provider\":\"claude-code\","
        "\"label\":\"Claude Code\",\"agent\":true,"
        "\"models\":[{\"id\":\"sonnet\",\"name\":\"Sonnet\"}]},"
        "{\"provider\":\"grok-build\",\"label\":\"Grok Build\","
        "\"agent\":true,\"models\":[{\"id\":\"g\",\"name\":\"G\"}]}]}";
    LrgWidget *combo;
    g_autofree gchar *chosen = NULL;

    set_up();
    answers("agent.show",
            "{\"agent\":{\"id\":\"ann\",\"name\":\"Ann\","
            "\"state\":\"running\"},\"settings\":{"
            "\"model.provider\":\"claude-code\","
            "\"model.model\":\"sonnet\",\"team\":\"desk\"}}");
    answers("model.list", LIST);
    hold("team.list");
    clawt_lrg_show_page(app, CLAWT_PAGE_AGENT);
    until_held("team.list");
    settle();
    combo = find_in(app->root, offers_item, "No team");
    g_assert_nonnull(combo);
    /* the first entry is no team */
    lrg_combo_box_set_selected(LRG_COMBO_BOX(combo), 0);
    chosen = g_strdup(clawt_lrg_combo_id(combo));
    g_assert_cmpstr(chosen, !=, "desk");
    release("team.list", "{\"teams\":[{\"id\":\"desk\",\"name\":\"desk\"},"
                         "{\"id\":\"den\",\"name\":\"den\"}]}");
    combo = find_in(app->root, offers_item, "den");
    g_assert_nonnull(combo);
    g_assert_cmpstr(clawt_lrg_combo_id(combo), ==, chosen);
}

/* ── The agent a page is of ───────────────────────────────────────── */

/* Longer than the window waits before it acts on a burst of events. */
static void
settle_long(void)
{
    gint64 end = g_get_monotonic_time() + 400000;

    while (g_get_monotonic_time() < end)
        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(1000);

    settle();
}

static const gchar ANN[] =
    "{\"agent\":{\"id\":\"ann\",\"name\":\"Ann\",\"state\":\"running\","
    "\"computer\":\"container\"},"
    "\"settings\":{\"name\":\"Ann\",\"model.provider\":\"claude-code\","
    "\"model.model\":\"sonnet\",\"team\":\"desk\"}}";
static const gchar BOB[] =
    "{\"agent\":{\"id\":\"bob\",\"name\":\"Bob\",\"state\":\"running\"},"
    "\"settings\":{\"name\":\"Bob\"}}";

/*
 * Until the next agent's page has come there is no button of the last
 * one's to press: each acts on the agent selected, which is another.
 */
static void
test_no_button_is_left_from_the_last_agent(void)
{
    set_up();
    answers("agent.show ann", ANN);
    answers("agent.show bob", BOB);
    clawt_lrg_show_page(app, CLAWT_PAGE_AGENT);
    settle();
    g_assert_nonnull(find_in(front(), is_button, "Delete this agent"));
    hold("agent.show");
    clawt_lrg_select_agent(app, "bob");
    until_held("agent.show");
    settle();
    g_assert_null(find_in(front(), is_button, "Delete this agent"));
    g_assert_null(find_in(front(), is_button, "Save changes"));
    release("agent.show", BOB);
    g_assert_nonnull(find_in(front(), is_button, "Delete this agent"));

    /* and the mailbox, whose Ack would go to the other one's */
    clawt_lrg_select_agent(app, "ann");
    answers("mailbox.list ann",
            "{\"items\":[{\"id\":\"m1\",\"from\":\"user\",\"body\":\"hello "
            "there\",\"state\":\"pending\"}]}");
    clawt_lrg_show_page(app, CLAWT_PAGE_MAILBOX);
    settle();
    g_assert_nonnull(find_in(front(), is_button, "Ack"));
    hold("mailbox.list");
    clawt_lrg_select_agent(app, "bob");
    until_held("mailbox.list");
    settle();
    g_assert_null(find_in(front(), is_button, "Ack"));
    release("mailbox.list", "{\"items\":[]}");

    /* the steps saved from one agent's screen, and the offer to stop it */
    clawt_lrg_select_agent(app, "ann");
    answers("steps.list ann",
            "{\"saved\":[{\"name\":\"log in\",\"steps\":[\"a\"]}]}");
    clawt_lrg_show_page(app, CLAWT_PAGE_COMPUTER);
    settle();
    if (find_in(front(), is_button, "Replay") != NULL) {
        hold("steps.list");
        clawt_lrg_select_agent(app, "bob");
        until_held("steps.list");
        settle();
        g_assert_null(find_in(front(), is_button, "Replay"));
        release("steps.list", "{\"saved\":[]}");
    } else {
        /* only drawn on the Screen view, which this agent does not have */
        g_test_message("no steps on screen");
    }

    clawt_lrg_select_agent(app, "ann");
    answers("turn.rescue ann",
            "{\"offers\":[{\"room\":\"dm:user:ann\",\"seconds\":600,"
            "\"choices\":[\"opus\"]}]}");
    clawt_lrg_show_page(app, CLAWT_PAGE_CHAT);
    settle();
    g_assert_true(shows("trying another model sends the same"));
    hold("turn.rescue");
    clawt_lrg_select_agent(app, "bob");
    until_held("turn.rescue");
    settle();
    g_assert_false(shows("trying another model sends the same"));
    release("turn.rescue", "{\"offers\":[]}");
}

static gboolean
is_scroller(LrgWidget *widget, gconstpointer data)
{
    gfloat most = 0.0f;

    if (!LRG_IS_SCROLL_BOX(widget))
        return FALSE;

    lrg_scroll_box_get_max_scroll(LRG_SCROLL_BOX(widget), NULL, &most);

    return most > *(const gfloat *)data;
}

/* As the client's own loop does it: a layout for every turn of it. */
static void
lay_out_for(guint ms)
{
    gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;

    while (g_get_monotonic_time() < end) {
        g_main_context_iteration(NULL, FALSE);
        lrg_widget_layout(LRG_WIDGET(app->canvas));
        g_usleep(1000);
    }
}

/*
 * The Agent page drawn again by a reload, with its lists still to come:
 * whoever was reading it is where they were, at the end of it too.
 */
static void
test_a_reload_keeps_the_place_on_the_page(void)
{
    LrgWidget *scroller;
    gfloat tall = 600.0f;
    gfloat most = 0.0f;
    guint i;

    set_up();
    answers("agent.show ann", ANN);
    clawt_lrg_show_page(app, CLAWT_PAGE_AGENT);
    lay_out_for(200);
    scroller = find_in(front(), is_scroller, &tall);
    g_assert_nonnull(scroller);
    lrg_scroll_box_get_max_scroll(LRG_SCROLL_BOX(scroller), NULL, &most);

    for (i = 0; i < 2; i++) {
        gfloat place = i == 0 ? 400.0f : most;
        guint shown = times_asked("agent.show");

        lrg_scroll_box_set_scroll_y(LRG_SCROLL_BOX(scroller), place);
        lay_out_for(50);
        hold("integration.list");
        publish(clawt_event_new("daemon.reloaded", NULL));
        lay_out_for(600);
        release("integration.list", "{\"integrations\":[]}");
        lay_out_for(100);
        g_assert_cmpuint(times_asked("agent.show"), >, shown);
        g_assert_cmpfloat_with_epsilon(
            lrg_scroll_box_get_scroll_y(LRG_SCROLL_BOX(scroller)), place,
            2.0f);
    }
}

/* "Reset?" about one agent, answered with another selected. */
static void
test_a_confirmed_reset_is_of_the_agent_asked_about(void)
{
    set_up();
    answers("agent.show ann", ANN);
    answers("agent.show bob", BOB);
    clawt_lrg_show_page(app, CLAWT_PAGE_AGENT);
    settle();
    press(front(), "Reset session");
    clawt_lrg_select_agent(app, "bob");
    settle();
    press(front(), "Reset");
    settle();
    g_assert_cmpuint(times_asked("agent.reset"), ==, 1);
    g_assert_cmpstr(clawt_ipc_payload_string(last_asked("agent.reset"),
                                             "agent"), ==, "ann");
}

/* Whether a save sent @key as @value. */
static gboolean
was_set(const gchar *key, const gchar *value)
{
    guint i;

    for (i = 0; i < daemon_.asked->len; i++) {
        Asked *asked = g_ptr_array_index(daemon_.asked, i);
        JsonObject *payload = asked->payload != NULL
            ? json_node_get_object(asked->payload) : NULL;

        if (g_strcmp0(asked->kind, "agent.set") == 0 &&
            g_strcmp0(clawt_ipc_payload_string(payload, "key"), key) == 0 &&
            g_strcmp0(clawt_ipc_payload_string(payload, "value"), value) == 0)
            return TRUE;
    }

    return FALSE;
}

static LrgWidget *last_match;

/* Finds nothing, and leaves the last one it passed in `last_match`. */
static gboolean
note_button(LrgWidget *widget, gconstpointer label)
{
    if (is_button(widget, label))
        last_match = widget;

    return FALSE;
}

/*
 * What is typed and not saved outlives the page being read again, and a
 * setting nobody touched follows the daemon.
 */
static void
test_unsaved_settings_survive_a_redraw(void)
{
    LrgWidget *name;
    LrgWidget *team;

    set_up();
    answers("agent.show ann", ANN);
    answers("team.list", "{\"teams\":[{\"id\":\"desk\",\"name\":\"desk\"},"
                         "{\"id\":\"den\",\"name\":\"den\"}]}");
    clawt_lrg_show_page(app, CLAWT_PAGE_AGENT);
    settle();
    name = find_in(front(), holds_text, "Ann");
    g_assert_nonnull(name);
    lrg_text_input_set_text(LRG_TEXT_INPUT(name), "Annabel");
    lrg_canvas_set_focused_widget(app->canvas, name);
    lrg_text_input_set_cursor_position(LRG_TEXT_INPUT(name), 3);
    team = find_in(front(), offers_item, "den");
    g_assert_nonnull(team);
    g_assert_cmpstr(clawt_lrg_combo_id(team), ==, "desk");
    lrg_combo_box_set_selected(LRG_COMBO_BOX(team), 0);
    press(front(), "Add a fallback");
    settle();
    g_assert_true(shows("Fallback 1"));

    /* somebody else gave it a note and reloaded */
    answers("agent.show ann",
            "{\"agent\":{\"id\":\"ann\",\"name\":\"Ann\","
            "\"state\":\"running\",\"computer\":\"container\"},"
            "\"settings\":{\"name\":\"Ann\","
            "\"model.provider\":\"claude-code\",\"model.model\":\"sonnet\","
            "\"team\":\"desk\",\"runtime.cli_path\":\"/opt/cli\"}}");
    publish(clawt_event_new("daemon.reloaded", NULL));
    settle_long();
    g_assert_cmpuint(times_asked("agent.show"), ==, 2);
    g_assert_nonnull(find_in(front(), holds_text, "/opt/cli"));
    g_assert_true(shows("Fallback 1"));
    team = find_in(front(), offers_item, "den");
    g_assert_cmpstr(clawt_lrg_combo_id(team), !=, "desk");
    name = find_in(front(), holds_text, "Annabel");
    g_assert_nonnull(name);
    /* and the keyboard is where it was */
    g_assert_true(lrg_canvas_get_focused_widget(app->canvas) == name);
    g_assert_cmpint(lrg_text_input_get_cursor_position(
                        LRG_TEXT_INPUT(name)), ==, 3);

    /* the picture has a Remove of its own, above it */
    find_in(front(), note_button, "Remove");
    g_assert_nonnull(last_match);
    g_signal_emit_by_name(last_match, "clicked");
    settle();
    g_assert_false(shows("Fallback 1"));
    press(front(), "Save changes");
    settle();
    g_assert_true(was_set("name", "Annabel"));
    g_assert_true(was_set("team", ""));

    /* saved, so no longer an edit: the page shows the daemon's own */
    answers("agent.show ann",
            "{\"agent\":{\"id\":\"ann\",\"name\":\"Ann\","
            "\"state\":\"running\"},\"settings\":{\"name\":\"Annie\"}}");
    publish(clawt_event_new("daemon.reloaded", NULL));
    settle_long();
    g_assert_null(find_in(front(), holds_text, "Annabel"));
    g_assert_nonnull(find_in(front(), holds_text, "Annie"));
}

/* ── The configuration read again ─────────────────────────────────── */

/* An agent added to the file, and `config reload` typed in a terminal. */
static void
test_a_reload_is_drawn(void)
{
    set_up();
    clawt_lrg_show_page(app, CLAWT_PAGE_SKILLS);
    settle();
    g_ptr_array_set_size(daemon_.asked, 0);
    answers("agent.list",
            "{\"agents\":[{\"id\":\"ann\",\"name\":\"Ann\","
            "\"state\":\"running\",\"dm_room\":\"dm:user:ann\"},"
            "{\"id\":\"cyd\",\"name\":\"Cydney\",\"state\":\"stopped\","
            "\"dm_room\":\"dm:user:cyd\"}]}");

    /* a burst is one read */
    publish(clawt_event_new("daemon.reloaded", NULL));
    publish(clawt_event_new("daemon.reloaded", NULL));
    settle_long();
    g_assert_cmpuint(times_asked("agent.list"), ==, 1);
    g_assert_cmpuint(times_asked("skill.list"), ==, 1);
    g_assert_true(shows("Cydney"));

    /* a conversation is not configuration, and is not read again */
    clawt_lrg_show_page(app, CLAWT_PAGE_CHAT);
    settle();
    g_ptr_array_set_size(daemon_.asked, 0);
    publish(clawt_event_new("daemon.reloaded", NULL));
    settle_long();
    g_assert_cmpuint(times_asked("agent.list"), ==, 1);
    g_assert_cmpuint(times_asked("room.history"), ==, 0);
}

/* What was typed about one fleet's operator is not saved to another's. */
static void
test_the_operator_of_one_fleet_is_not_saved_to_another(void)
{
    g_autoptr(ClawtConnection) connection = NULL;
    g_autofree gchar *text = NULL;

    set_up();
    answers("operator.get",
            "{\"text\":\"the first fleet's\",\"enabled\":true}");
    clawt_lrg_show_page(app, CLAWT_PAGE_MEMORY);
    settle();
    lrg_text_editor_set_text(LRG_TEXT_EDITOR(find_in(front(), is_editor,
                                                     NULL)),
                             "the first fleet's, edited");

    connection = clawt_connection_copy(app->connection);
    answers("operator.get",
            "{\"text\":\"the second fleet's\",\"enabled\":true}");
    hold("operator.get");
    clawt_lrg_app_switch_connection(app, connection);
    settle();
    clawt_lrg_show_page(app, CLAWT_PAGE_MEMORY);
    until_held("operator.get");
    settle();
    g_ptr_array_set_size(daemon_.asked, 0);

    /* not read yet, so nothing here is an edit of it */
    press(front(), "Save profile");
    settle();
    g_assert_cmpuint(times_asked("operator.set"), ==, 0);
    release("operator.get",
            "{\"text\":\"the second fleet's\",\"enabled\":true}");
    text = clawt_lrg_editor_text(find_in(front(), is_editor, NULL));
    g_assert_cmpstr(text, ==, "the second fleet's");
}

/*
 * The profile was changed elsewhere since it was read.  Nothing is
 * written over that; it is said, the text stays, and a second press is a
 * decision to replace it.
 */
static void
test_an_older_profile_is_not_written_over_a_newer(void)
{
    g_autofree gchar *kept = NULL;
    LrgWidget *editor;

    set_up();
    answers("operator.get", "{\"text\":\"one\",\"enabled\":true}");
    clawt_lrg_show_page(app, CLAWT_PAGE_MEMORY);
    settle();
    editor = find_in(front(), is_editor, NULL);
    lrg_text_editor_set_text(LRG_TEXT_EDITOR(editor), "one, edited");

    /* looked at again meanwhile: the edit stays, and so does its base */
    answers("operator.get",
            "{\"text\":\"two, from elsewhere\",\"enabled\":true}");
    clawt_lrg_show_page(app, CLAWT_PAGE_CHAT);
    settle();
    clawt_lrg_show_page(app, CLAWT_PAGE_MEMORY);
    settle();
    answers("operator.set", "?changed");
    press(front(), "Save profile");
    settle();
    g_assert_cmpstr(clawt_ipc_payload_string(last_asked("operator.set"),
                                             "text"), ==, "one, edited");
    g_assert_cmpstr(clawt_ipc_payload_string(last_asked("operator.set"),
                                             "base"), ==, "one");
    kept = clawt_lrg_editor_text(editor);
    g_assert_cmpstr(kept, ==, "one, edited");

    answers("operator.set", "{}");
    press(front(), "Save profile");
    settle();
    g_assert_cmpstr(clawt_ipc_payload_string(last_asked("operator.set"),
                                             "text"), ==, "one, edited");
    g_assert_cmpstr(clawt_ipc_payload_string(last_asked("operator.set"),
                                             "base"), ==,
                    "two, from elsewhere");
}

/* Stopping the idle ones stops the ones the dialog counted. */
static void
test_the_idle_ones_are_the_ones_counted(void)
{
    static const gchar ONE[] =
        "{\"agents\":[{\"id\":\"ann\",\"name\":\"Ann\","
        "\"state\":\"running\",\"idle\":\"%s\"},"
        "{\"id\":\"bob\",\"name\":\"Bob\","
        "\"state\":\"running\",\"idle\":\"%s\"}]}";
    const gchar *idle = clawt_usage_idle_label(CLAWT_IDLE_IDLE);
    g_autofree gchar *before = g_strdup_printf(ONE, idle, "busy");
    g_autofree gchar *after = g_strdup_printf(ONE, idle, idle);

    set_up();
    answers("usage.summary", before);
    clawt_lrg_show_page(app, CLAWT_PAGE_FLEET);
    settle();
    press(front(), "Stop the idle ones (1)");
    g_assert_true(shows("Stop 1 idle agent?"));
    answers("usage.summary", after);
    publish(clawt_event_new("agent.state", "bob"));
    g_ptr_array_set_size(daemon_.asked, 0);
    press(front(), "Stop them");
    settle();
    g_assert_cmpuint(times_asked("agent.stop"), ==, 1);
    g_assert_cmpstr(subject_of(last_asked("agent.stop")), ==, "ann");
}

#ifdef CLAWT_HAVE_OFFICE
static guint
count_buttons(LrgWidget *widget, const gchar *label)
{
    guint n = is_button(widget, label) ? 1 : 0;
    guint i;

    if (LRG_IS_CONTAINER(widget)) {
        GList *children = lrg_container_get_children(LRG_CONTAINER(widget));

        for (i = 0; i < g_list_length(children); i++)
            n += count_buttons(g_list_nth_data(children, i), label);
    }

    return n;
}

/* Two world lists at once draw the custodians once. */
static void
test_the_custodians_are_drawn_once(void)
{
    set_up();
    answers("office.worlds",
            "{\"enabled\":true,\"current\":\"a\","
            "\"worlds\":[{\"id\":\"a\",\"name\":\"A\"}]}");
    hold("office.custodians");
    clawt_lrg_show_page(app, CLAWT_PAGE_OFFICE);
    until_held("office.custodians");
    clawt_lrg_office_page()->refresh(app);
    settle();
    g_assert_cmpuint(times_asked("office.custodians"), ==, 2);
    release("office.custodians", "{\"team\":null}");
    g_assert_cmpuint(count_buttons(app->root, "Create custodial team"), ==, 1);
}
#endif

static gboolean
is_expander(LrgWidget *widget, gconstpointer title)
{
    return LRG_IS_EXPANDER(widget) &&
           g_strcmp0(lrg_expander_get_title(LRG_EXPANDER(widget)), title) == 0;
}

/* The log somebody opened stays open when a notice arrives. */
static void
test_the_earlier_log_stays_open(void)
{
    LrgWidget *earlier;

    set_up();
    answers("notice.list", "{\"notices\":[],\"unread\":0}");
    answers("event.list",
            "{\"events\":[{\"kind\":\"agent.started\","
            "\"subject\":\"ann\",\"time\":1000000,\"ts\":1000000}]}");
    clawt_lrg_alerts_toggle(app);
    settle();
    earlier = find_in(app->root, is_expander, "Earlier, from the daemon's log");
    g_assert_nonnull(earlier);
    lrg_expander_set_expanded(LRG_EXPANDER(earlier), TRUE);
    settle();
    g_assert_cmpuint(times_asked("event.list"), ==, 1);
    clawt_lrg_alerts_refresh(app);
    settle();
    g_assert_true(find_in(app->root, is_expander,
                          "Earlier, from the daemon's log") == earlier);
    g_assert_true(lrg_expander_get_expanded(LRG_EXPANDER(earlier)));
    g_assert_cmpuint(times_asked("event.list"), ==, 1);

    /* another daemon's log is not this one's */
    switch_daemon();
    clawt_lrg_alerts_refresh(app);
    settle();
    g_assert_false(lrg_expander_get_expanded(LRG_EXPANDER(earlier)));
    clawt_lrg_alerts_toggle(app);
    settle();
}

/* The YAML box under the form, by what "Form to YAML" put in it. */
static gboolean
holds_yaml(LrgWidget *widget, gconstpointer needle)
{
    g_autofree gchar *text = NULL;

    if (!LRG_IS_TEXT_EDITOR(widget))
        return FALSE;

    text = clawt_lrg_editor_text(widget);
    return strstr(text, needle) != NULL;
}

/*
 * A switch turned beside a YAML edit is a change to the form, and the two
 * are not saved one over the other.
 */
static void
test_the_routine_builder_hears_every_control(void)
{
    LrgWidget *yaml;
    LrgWidget *box;
    g_autofree gchar *text = NULL;
    g_autofree gchar *edited = NULL;

    set_up();
    answers("routine.list",
            "{\"routines\":[{\"id\":\"watch\",\"kind\":\"conditional\","
            "\"agent\":\"ann\",\"instructions\":\"look\","
            "\"description\":\"before\",\"every\":\"10m\","
            "\"fire\":\"on_change\",\"proactive\":false,"
            "\"when\":{\"command\":\"true\"}}]}");
    clawt_lrg_routines_edit(app, "watch");
    settle();
    press(front(), "Form to YAML");
    yaml = find_in(front(), holds_yaml, "description: before");
    g_assert_nonnull(yaml);
    text = clawt_lrg_editor_text(yaml);
    edited = g_strconcat(text, "# a note\n", NULL);

    box = find_in(front(), is_switch, "Read-only");
    g_assert_nonnull(box);
    lrg_checkbox_set_checked(LRG_CHECKBOX(box),
                             !clawt_lrg_switch_active(box));
    lrg_text_editor_set_text(LRG_TEXT_EDITOR(yaml), edited);
    hold("routine.update");
    press(front(), "Save");
    until_held("routine.update");
    g_assert_true(json_object_get_boolean_member_with_default(
        last_asked("routine.update"), "read_only", FALSE) ==
        clawt_lrg_switch_active(box));

    /* drawn again while the save is out, it is still one save */
    press(front(), "Add condition");
    press(front(), "Save");
    settle();
    g_assert_cmpuint(times_asked("routine.update"), ==, 1);
    release("routine.update", "!not now");
}

static gboolean
is_vault_switch(LrgWidget *widget, gconstpointer name)
{
    return LRG_IS_CHECKBOX(widget) &&
           g_strcmp0(g_object_get_data(G_OBJECT(widget), "clawt-vault-name"),
                     name) == 0;
}

/*
 * Two secrets ticked before the first is answered are both granted: each
 * switch sends the whole list, so the second builds on the first (#1002).
 */
static void
test_two_secrets_ticked_at_once(void)
{
    set_up();
    answers("agent.list",
            "{\"agents\":["
            "{\"id\":\"ann\",\"name\":\"Ann\",\"state\":\"running\","
            " \"dm_room\":\"dm:user:ann\",\"browser\":\"gsurf\"},"
            "{\"id\":\"bob\",\"name\":\"Bob\",\"state\":\"running\","
            " \"dm_room\":\"dm:user:bob\"}]}");
    answers("vault.list",
            "{\"agent\":\"ann\",\"entries\":["
            "{\"name\":\"mail\",\"granted\":false},"
            "{\"name\":\"shop\",\"granted\":false}]}");
    clawt_lrg_refresh_fleet(app);
    settle();
    clawt_lrg_show_page(app, CLAWT_PAGE_COMPUTER);
    settle();
    answers("browser.frame", "{\"agent\":\"ann\",\"running\":false}");
    press(front(), clawt_computer_view_nth_label(CLAWT_COMPUTER_VIEW_BROWSER));
    settle();

    /* the line under the switches is a paragraph, and is drawn as one */
    lrg_text_input_set_text(
        LRG_TEXT_INPUT(find_in(front(), is_input, "https://example.org")),
        "https://a.example");
    hold("browser.open");
    press(front(), "Open");
    g_assert_true(shows("Opening"));
    release("browser.open", "{}");

    hold("agent.set");
    lrg_checkbox_set_checked(
        LRG_CHECKBOX(find_in(front(), is_vault_switch, "mail")), TRUE);
    until_held("agent.set");
    lrg_checkbox_set_checked(
        LRG_CHECKBOX(find_in(front(), is_vault_switch, "shop")), TRUE);
    settle();
    g_assert_cmpuint(times_asked("agent.set"), ==, 2);
    g_assert_cmpstr(clawt_ipc_payload_string(last_asked("agent.set"),
                                             "value"), ==, "mail,shop");

    /* and the list is read again once both are answered, not before */
    g_ptr_array_set_size(daemon_.asked, 0);
    release("agent.set", "{}");
    g_assert_cmpuint(times_asked("vault.list"), ==, 1);

    press(front(), clawt_computer_view_nth_label(CLAWT_COMPUTER_VIEW_SHELL));
    settle();
}

/* What the daemon says about a screen nobody can watch is on the page. */
static void
test_the_screen_page_says_why(void)
{
    set_up();
    answers("agent.list",
            "{\"agents\":[{\"id\":\"ann\",\"name\":\"Ann\","
            "\"state\":\"running\",\"dm_room\":\"dm:user:ann\","
            "\"computer_screen\":true}]}");
    answers("computer.screen",
            "{\"agent\":\"ann\",\"observable\":false,"
            "\"error\":\"the display is shut\"}");
    clawt_lrg_refresh_fleet(app);
    settle();
    clawt_lrg_show_page(app, CLAWT_PAGE_COMPUTER);
    settle();
    press(front(), clawt_computer_view_nth_label(CLAWT_COMPUTER_VIEW_SCREEN));
    settle();
    g_assert_true(shows("the display is shut"));

    press(front(), clawt_computer_view_nth_label(CLAWT_COMPUTER_VIEW_SHELL));
    settle();
}

int
main(int argc, char *argv[])
{
    g_autofree gchar *config = NULL;
    g_autofree gchar *cache = NULL;
    g_autofree gchar *data = NULL;
    g_autofree gchar *state = NULL;
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;
    gint result;

    scratch = g_dir_make_tmp("clawt-lrgr-XXXXXX", NULL);
    config = g_build_filename(scratch, "config", NULL);
    cache = g_build_filename(scratch, "cache", NULL);
    data = g_build_filename(scratch, "data", NULL);
    state = g_build_filename(scratch, "state", NULL);

    /* before anything reads one: GLib caches them on first use */
    g_setenv("XDG_CONFIG_HOME", config, TRUE);
    g_setenv("XDG_CACHE_HOME", cache, TRUE);
    g_setenv("XDG_DATA_HOME", data, TRUE);
    g_setenv("XDG_STATE_HOME", state, TRUE);

    /* nor the desktop's bus: the app owns a name on it and asks a portal */
    g_setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent", TRUE);

    g_test_init(&argc, &argv, NULL);

    path = g_build_filename(scratch, "d.sock", NULL);
    daemon_.asked = g_ptr_array_new_with_free_func(asked_free);
    daemon_.held = g_ptr_array_new();
    daemon_.answers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                            g_free);
    daemon_.holding = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                            NULL);
    daemon_.bus = clawt_event_bus_new(64);
    daemon_.server = clawt_ipc_server_new(path);
    clawt_ipc_server_set_handler(daemon_.server, on_request, NULL, NULL);
    clawt_ipc_server_attach_bus(daemon_.server, daemon_.bus);
    clawt_ipc_server_start(daemon_.server, &error);
    g_assert_no_error(error);

    g_test_add_func("/lrgui/replies/no-button-is-left-from-the-last-agent",
                    test_no_button_is_left_from_the_last_agent);
    g_test_add_func("/lrgui/replies/a-reset-is-of-the-agent-asked-about",
                    test_a_confirmed_reset_is_of_the_agent_asked_about);
    g_test_add_func("/lrgui/replies/unsaved-settings-survive-a-redraw",
                    test_unsaved_settings_survive_a_redraw);
    g_test_add_func("/lrgui/replies/a-reload-is-drawn",
                    test_a_reload_is_drawn);
    g_test_add_func("/lrgui/replies/one-fleets-operator-is-not-anothers",
                    test_the_operator_of_one_fleet_is_not_saved_to_another);
    g_test_add_func("/lrgui/replies/refused-form-stays-up",
                    test_a_refused_form_stays_up);
    g_test_add_func("/lrgui/replies/a-form-waits-for-its-answer",
                    test_a_form_waits_for_its_answer);
    g_test_add_func("/lrgui/replies/the-routine-chooser-is-freed",
                    test_the_routine_chooser_is_freed);
    g_test_add_func("/lrgui/replies/a-skill-goes-to-the-agent-it-was-for",
                    test_a_skill_goes_to_the_agent_it_was_for);
    g_test_add_func("/lrgui/replies/a-session-made-elsewhere-leaves-the-chat",
                    test_a_session_made_elsewhere_leaves_the_chat);
    g_test_add_func("/lrgui/replies/a-sent-reply-leaves-another-draft",
                    test_a_sent_reply_leaves_another_draft);
    g_test_add_func("/lrgui/replies/the-new-messages-rule-is-kept",
                    test_the_new_messages_rule_is_kept);
    g_test_add_func("/lrgui/replies/a-message-during-a-load-stays",
                    test_a_message_during_a_load_stays);
    g_test_add_func("/lrgui/replies/an-editor-message-goes-where-it-began",
                    test_an_editor_message_goes_where_it_began);
    g_test_add_func("/lrgui/replies/a-draft-survives-a-switch",
                    test_a_draft_survives_a_switch);
    g_test_add_func("/lrgui/replies/a-masked-card-can-be-seen",
                    test_a_masked_card_can_be_seen);
    g_test_add_func("/lrgui/replies/a-typed-answer-survives-an-event",
                    test_a_typed_answer_survives_an_event);
    g_test_add_func("/lrgui/replies/an-unsaved-switch-survives-an-event",
                    test_an_unsaved_switch_survives_an_event);
    g_test_add_func("/lrgui/replies/an-unsaved-number-survives-a-save",
                    test_an_unsaved_number_survives_a_save);
    g_test_add_func("/lrgui/replies/an-unsaved-threshold-survives-an-event",
                    test_an_unsaved_threshold_survives_an_event);
    g_test_add_func("/lrgui/replies/a-rule-is-added-to-the-rules-there-are",
                    test_a_rule_is_added_to_the_rules_there_are);
    g_test_add_func("/lrgui/replies/a-rule-is-added-once",
                    test_a_rule_is_added_once);
    g_test_add_func("/lrgui/replies/a-project-is-created-once",
                    test_a_project_is_created_once);
    g_test_add_func("/lrgui/replies/a-corrected-connections-file-is-kept",
                    test_a_corrected_connections_file_is_kept);
    g_test_add_func("/lrgui/replies/a-new-secret-is-left-on-screen",
                    test_a_new_secret_is_left_on_screen);
    g_test_add_func("/lrgui/replies/deleting-offers-the-distrobox",
                    test_deleting_offers_the_distrobox);
    g_test_add_func("/lrgui/replies/the-flow-page-forgets-the-last-fleet",
                    test_the_flow_page_forgets_the_last_fleet);
    g_test_add_func("/lrgui/replies/a-board-filter-survives-a-new-agent",
                    test_a_board_filter_survives_a_new_agent);
#ifdef CLAWT_HAVE_OFFICE
    g_test_add_func("/lrgui/replies/the-office-follows-the-switch",
                    test_the_office_follows_the_switch);
#endif

    g_test_add_func("/lrgui/replies/a-picture-is-asked-of-each-daemon",
                    test_a_picture_is_asked_of_each_daemon);
    g_test_add_func("/lrgui/replies/a-send-does-not-follow-the-switch",
                    test_a_send_does_not_follow_the_switch);
    g_test_add_func("/lrgui/replies/a-refused-board-replaces-the-last",
                    test_a_refused_board_replaces_the_last);
    g_test_add_func("/lrgui/replies/a-refused-verification-can-be-answered",
                    test_a_refused_verification_can_be_answered);
    g_test_add_func("/lrgui/replies/the-decisions-badge-survives-a-refusal",
                    test_the_decisions_badge_survives_a_refusal);
    g_test_add_func("/lrgui/replies/a-late-remote-open-stays-behind",
                    test_a_late_remote_open_stays_behind);
    g_test_add_func("/lrgui/replies/a-command-prints-in-its-own-console",
                    test_a_command_prints_in_its_own_console);
    g_test_add_func("/lrgui/replies/a-choice-survives-its-list",
                    test_a_choice_survives_its_list);
    g_test_add_func("/lrgui/replies/the-idle-ones-are-the-ones-counted",
                    test_the_idle_ones_are_the_ones_counted);
#ifdef CLAWT_HAVE_OFFICE
    g_test_add_func("/lrgui/replies/the-custodians-are-drawn-once",
                    test_the_custodians_are_drawn_once);
#endif
    g_test_add_func("/lrgui/replies/the-earlier-log-stays-open",
                    test_the_earlier_log_stays_open);
    g_test_add_func("/lrgui/replies/the-screen-page-says-why",
                    test_the_screen_page_says_why);
    g_test_add_func("/lrgui/replies/a-reload-keeps-the-place-on-the-page",
                    test_a_reload_keeps_the_place_on_the_page);
    g_test_add_func("/lrgui/replies/a-task-says-what-it-waits-for",
                    test_a_task_says_what_it_waits_for);
    g_test_add_func("/lrgui/replies/the-rule-pressed-is-the-rule-removed",
                    test_the_rule_pressed_is_the_rule_removed);
    g_test_add_func("/lrgui/replies/an-older-profile-is-not-written",
                    test_an_older_profile_is_not_written_over_a_newer);
    g_test_add_func("/lrgui/replies/two-secrets-ticked-at-once",
                    test_two_secrets_ticked_at_once);
    g_test_add_func("/lrgui/replies/the-routine-builder-hears-every-control",
                    test_the_routine_builder_hears_every_control);

    result = g_test_run();

    g_clear_pointer(&app, clawt_lrg_app_free);
    clawt_ipc_server_stop(daemon_.server);
    settle();
    g_clear_object(&daemon_.server);
    g_clear_object(&daemon_.bus);
    g_ptr_array_unref(daemon_.asked);
    g_ptr_array_unref(daemon_.held);
    g_hash_table_unref(daemon_.answers);
    g_hash_table_unref(daemon_.holding);
    clawt_test_remove_tree(scratch);
    g_free(scratch);

    return result;
}
