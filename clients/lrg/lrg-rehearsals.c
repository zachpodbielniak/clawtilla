/*
 * lrg-rehearsals.c - The Rehearsals page (VENTURE #148)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A rehearsal runs a piece of work against throwaway copies of the
 * agents it involves and reports what would have happened
 * (docs/rehearsals.org).  This page lists them (rehearsal.list), reads
 * one's report (rehearsal.get), cancels a running one (rehearsal.cancel),
 * removes a finished one (rehearsal.delete) and starts one from a brief
 * (rehearsal.start).  It also owns the Rehearse actions the Routines,
 * Triggers and Tasks pages and the agent's Overview offer, so the four
 * report a new rehearsal the same way.
 *
 * Nothing about a report is worded here.  Each row is
 * clawt_rehearsal_summary_line() and the report is
 * clawt_rehearsal_render_text(), the readers the CLI's `rehearsal show`
 * and the GTK and web pages use, so all four say the same thing about one
 * rehearsal.  Which rows may be cancelled and which lines are drawn in
 * the highlight colour is lrg-work-model.c, tested without a display.
 */

#include "clawt-lrg.h"
#include "clawt-lrg-work-model.h"

/*
 * How long a burst of rehearsal.* events is gathered before the page
 * reads again.  A running rehearsal publishes rehearsal.step for every
 * call a copy makes; asking for the list and the whole report once per
 * call would send dozens of requests a second for one page.
 */
#define REHEARSALS_REFRESH_DELAY_MS (400)

/* How tall the report's scroller is, before the window's scale. */
#define REHEARSALS_REPORT_HEIGHT (360.0f)

static struct {
    LrgWidget   *list;       /* the rows; borrowed, the page holds it */
    LrgWidget   *heading;    /* the selected rehearsal's summary line */
    LrgWidget   *report;     /* one mono label per line of the report */
    JsonNode    *cached;     /* the last rehearsal.list reply, nullable */
    gchar       *selected;   /* the rehearsal whose report is shown */
    guint        list_seq;
    guint        report_seq;
    gboolean     pending;    /* a delayed refresh is already attached */
} rh;

static void ask_list(ClawtLrgApp *app, ClawtLrgRequestFlags flags);
static void ask_report(ClawtLrgApp *app, ClawtLrgRequestFlags flags);

/* ── Starting one ─────────────────────────────────────────────────── */

/*
 * rehearsal.start answered with the new rehearsal's summary.  Its id is
 * said in the toast, as a task's creation is, and becomes the page's
 * selection, so opening Rehearsals next lands on its report.
 */
static void
on_started(ClawtLrgApp *app, JsonNode *reply, const GError *error,
           gpointer user_data)
{
    JsonObject *root = clawt_ipc_reply_object(reply);
    const gchar *id;
    g_autofree gchar *text = NULL;

    (void)error;
    (void)user_data;

    /* a refusal (no source, a VM, no bubblewrap) was already toasted */
    if (root == NULL)
        return;

    id = clawt_ipc_payload_string(root, "id");

    if (id == NULL) {
        clawt_lrg_toast(app, "Rehearsal started. It is in Rehearsals.");
        return;
    }

    g_free(rh.selected);
    rh.selected = g_strdup(id);
    text = g_strdup_printf("Rehearsal %s started. Its report is in "
                           "Rehearsals.", id);
    clawt_lrg_toast(app, text);

    if (app->page == CLAWT_PAGE_REHEARSALS && rh.list != NULL) {
        ask_list(app, CLAWT_LRG_QUIET);
        ask_report(app, CLAWT_LRG_QUIET);
    }
}

void
clawt_lrg_rehearse(ClawtLrgApp *app, const gchar *key, const gchar *id)
{
    if (app == NULL || key == NULL || id == NULL || *id == '\0')
        return;

    clawt_lrg_request(app, "rehearsal.start",
                      clawt_lrg_rehearsal_source_payload(key, id),
                      CLAWT_LRG_REQUEST_NONE, on_started, NULL, NULL);
}

/* The Rehearse form's controls; borrowed, the dialog owns them. */
typedef struct {
    LrgWidget *agent;
    LrgWidget *brief;
    LrgWidget *budget;
} RehearseForm;

/*
 * Rehearse: the model checks the form and builds the request, so a
 * refusal keeps the dialog up with what was typed still in it.
 */
static gboolean
on_form_response(ClawtLrgApp *app, LrgDialog *dialog, gint response,
                 gpointer user_data)
{
    RehearseForm *form = user_data;
    g_autofree gchar *brief = clawt_lrg_editor_text(form->brief);
    g_autofree gchar *refusal = NULL;
    JsonNode *payload;

    (void)dialog;
    (void)response;

    payload = clawt_lrg_rehearsal_start_payload(
        clawt_lrg_combo_id(form->agent), brief,
        clawt_lrg_entry_text(form->budget), &refusal);

    if (payload == NULL) {
        clawt_lrg_toast(app, refusal);
        return FALSE;
    }

    clawt_lrg_request(app, "rehearsal.start", payload,
                      CLAWT_LRG_REQUEST_NONE, on_started, NULL, NULL);
    return TRUE;
}

void
clawt_lrg_rehearse_form(ClawtLrgApp *app, const gchar *agent_id)
{
    RehearseForm *form;
    LrgWidget *content;
    g_auto(GStrv) ids = NULL;
    g_auto(GStrv) labels = NULL;

    if (app == NULL)
        return;

    form = g_new0(RehearseForm, 1);
    content = clawt_lrg_form_new();

    /*
     * The fleet as the window last read it.  The agent the form was
     * opened from is chosen; from the page, the selected agent is.
     */
    clawt_lrg_work_agent_choices(app->agents, &ids, &labels);
    form->agent = clawt_lrg_combo((const gchar *const *)ids,
                                  (const gchar *const *)labels,
                                  agent_id != NULL ? agent_id
                                                   : app->agent_id);
    form->brief = clawt_lrg_editor("", NULL);
    lrg_widget_set_min_size(form->brief, 0.0f, 120.0f);
    form->budget = clawt_lrg_entry(NULL, "2.00");

    clawt_lrg_form_add(content, "Agent", form->agent,
                       "A throwaway copy of it does the work. The agent "
                       "itself is not touched.");
    clawt_lrg_form_add(content, "Brief", form->brief,
                       "The work, as a delegation would hand it over. The "
                       "copy is not told it is being rehearsed.");
    clawt_lrg_form_add(content, "Budget in dollars (optional)", form->budget,
                       "Empty uses the fleet's rehearsal budget. A "
                       "rehearsal may ask for less, never more.");

    g_object_unref(clawt_lrg_dialog(
        app, "Rehearse",
        "Reads run for real. Anything that would leave the fleet is "
        "recorded and answered with a stub, never sent.",
        content, "Rehearse", FALSE, on_form_response, form, g_free));
    g_object_unref(content);
}

/* ── The report ───────────────────────────────────────────────────── */

/*
 * One label per line, in a monospace face, so the report's columns line
 * up as they do in a terminal.  A held call -- stubbed or contained,
 * answered without being made -- is drawn in the theme's warning tone:
 * those lines are what a person reads a rehearsal for.
 */
static void
draw_report(const gchar *text)
{
    g_auto(GStrv) lines = NULL;
    guint n;
    guint i;

    clawt_lrg_clear(rh.report);

    if (text == NULL)
        return;

    lines = g_strsplit(text, "\n", -1);
    n = g_strv_length(lines);

    /* the text ends with a newline, which leaves one empty piece */
    if (n > 0 && *lines[n - 1] == '\0')
        n--;

    for (i = 0; i < n; i++) {
        /* an empty label has no height, and the gap is the paragraph */
        LrgWidget *label = clawt_lrg_label(*lines[i] != '\0' ? lines[i]
                                                             : " ",
                                           "mono");

        if (clawt_lrg_rehearsal_line_is_held(lines[i]))
            lrg_widget_add_class(label, clawt_lrg_tone_class("warn"));

        clawt_lrg_take(rh.report, label);
    }
}

static void
on_report(ClawtLrgApp *app, JsonNode *reply, const GError *error,
          gpointer user_data)
{
    JsonObject *root;
    g_autofree gchar *line = NULL;
    g_autofree gchar *text = NULL;

    /* a later selection, or a later read of this one, has moved on */
    if (GPOINTER_TO_UINT(user_data) != rh.report_seq || rh.report == NULL)
        return;

    root = clawt_ipc_reply_object(reply);

    if (root == NULL) {
        g_autofree gchar *said = g_strdup_printf(
            "Could not read rehearsal %s: %s",
            rh.selected != NULL ? rh.selected : "?",
            (error != NULL && error->message != NULL) ? error->message
                                                      : "no answer");

        clawt_lrg_paragraph_set_text(rh.heading, said);
        draw_report(NULL);
        clawt_lrg_app_wake(app);
        return;
    }

    line = clawt_rehearsal_summary_line(root);
    text = clawt_rehearsal_render_text(root);
    clawt_lrg_paragraph_set_text(rh.heading, line);
    draw_report(text);
    clawt_lrg_app_wake(app);
}

static void
ask_report(ClawtLrgApp *app, ClawtLrgRequestFlags flags)
{
    if (rh.report == NULL)
        return;

    rh.report_seq++;

    if (rh.selected == NULL) {
        clawt_lrg_paragraph_set_text(rh.heading,
                                     "Choose a rehearsal to read its report.");
        draw_report(NULL);
        return;
    }

    /*
     * A running rehearsal's report is built fresh on every read, so it
     * grows while it is watched; a finished one is read from its file.
     */
    clawt_lrg_request(app, "rehearsal.get",
                      clawt_ipc_payload_new("id", rh.selected, NULL),
                      flags, on_report, GUINT_TO_POINTER(rh.report_seq),
                      NULL);
}

/* ── The rows and their buttons ───────────────────────────────────── */

static void draw_list(ClawtLrgApp *app);

/* A row's button: copied off it first, since redrawing frees it. */
static gchar *
button_id(LrgButton *button)
{
    return g_strdup(g_object_get_data(G_OBJECT(button), "rehearsal-id"));
}

static void
on_report_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autofree gchar *id = button_id(button);

    if (id == NULL)
        return;

    g_free(rh.selected);
    rh.selected = g_steal_pointer(&id);
    draw_list(app);
    ask_report(app, CLAWT_LRG_REQUEST_NONE);
}

static void
on_cancelled(ClawtLrgApp *app, JsonNode *reply, const GError *error,
             gpointer user_data)
{
    g_autofree gchar *text = NULL;

    (void)error;

    if (reply == NULL)
        return;

    text = g_strdup_printf("Cancelled rehearsal %s. Its report so far is "
                           "kept.", (const gchar *)user_data);
    clawt_lrg_toast(app, text);
    ask_list(app, CLAWT_LRG_QUIET);
    ask_report(app, CLAWT_LRG_QUIET);
}

/*
 * Not asked first: cancelling a rehearsal stops throwaway copies and
 * keeps the report, so nothing that matters is lost by a slip.
 */
static void
on_cancel_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autofree gchar *id = button_id(button);

    if (id == NULL)
        return;

    clawt_lrg_request(app, "rehearsal.cancel",
                      clawt_ipc_payload_new("id", id, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_cancelled,
                      g_strdup(id), g_free);
}

static void
on_deleted(ClawtLrgApp *app, JsonNode *reply, const GError *error,
           gpointer user_data)
{
    const gchar *id = user_data;
    g_autofree gchar *text = NULL;

    (void)error;

    if (reply == NULL)
        return;

    if (g_strcmp0(rh.selected, id) == 0)
        g_clear_pointer(&rh.selected, g_free);

    text = g_strdup_printf("Removed rehearsal %s", id);
    clawt_lrg_toast(app, text);
    ask_list(app, CLAWT_LRG_QUIET);
    ask_report(app, CLAWT_LRG_QUIET);
}

static void
on_remove_confirmed(ClawtLrgApp *app, gpointer user_data)
{
    clawt_lrg_request(app, "rehearsal.delete",
                      clawt_ipc_payload_new("id", user_data, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_deleted,
                      g_strdup(user_data), g_free);
}

/* Asked first: the report and its transcripts go, and are not kept. */
static void
on_remove_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autofree gchar *id = button_id(button);

    if (id == NULL)
        return;

    clawt_lrg_confirm(app, "Remove this rehearsal?",
                      "Its report and transcripts are deleted. The agents "
                      "it rehearsed are not touched.",
                      "Remove", TRUE, on_remove_confirmed,
                      g_steal_pointer(&id), g_free);
}

static LrgWidget *
row_button(ClawtLrgApp *app, const gchar *label, const gchar *style,
           GCallback callback, const gchar *id)
{
    LrgWidget *button = clawt_lrg_button(label, style, callback, app);

    g_object_set_data_full(G_OBJECT(button), "rehearsal-id", g_strdup(id),
                           g_free);
    return button;
}

/*
 * A card per rehearsal: the library's summary line, its state, and the
 * buttons it can take -- Cancel only while it runs, Remove only once it
 * has ended, the daemon's own rule (AGENT_STATE refuses the other).
 */
static LrgWidget *
rehearsal_card(ClawtLrgApp *app, const ClawtLrgRehearsalRow *row)
{
    LrgWidget *body = clawt_lrg_vbox(6.0f);
    LrgWidget *line = clawt_lrg_hbox(8.0f);
    LrgWidget *card;

    clawt_lrg_take(body, clawt_lrg_one_line(row->line, "mono"));
    clawt_lrg_take(line, clawt_lrg_badge(row->state != NULL ? row->state
                                                            : "?",
                                         row->running ? "info"
                                                      : "neutral"));
    clawt_lrg_take(line, row_button(app, "Report", "flat",
                                    G_CALLBACK(on_report_clicked), row->id));

    if (row->running)
        clawt_lrg_take(line, row_button(app, "Cancel", "flat",
                                        G_CALLBACK(on_cancel_clicked),
                                        row->id));
    else
        clawt_lrg_take(line, row_button(app, "Remove", "danger",
                                        G_CALLBACK(on_remove_clicked),
                                        row->id));

    clawt_lrg_take(body, line);
    card = clawt_lrg_card(body);

    if (g_strcmp0(row->id, rh.selected) == 0)
        lrg_widget_add_class(card, "clawt-row-selected");

    if (row->running)
        lrg_widget_add_class(card, "clawt-busy");

    return card;
}

/* Draws the list held in rh.cached, so a selection redraws without asking. */
static void
draw_list(ClawtLrgApp *app)
{
    g_autoptr(GPtrArray) rows = NULL;
    guint i;

    if (rh.list == NULL)
        return;

    clawt_lrg_clear(rh.list);

    if (rh.cached == NULL) {
        clawt_lrg_take(rh.list, clawt_lrg_empty_state(
            "Rehearsals are unavailable",
            "Check the daemon connection, then reopen Rehearsals to "
            "retry."));
        clawt_lrg_app_wake(app);
        return;
    }

    rows = clawt_lrg_rehearsal_rows(rh.cached);

    if (rows->len == 0) {
        clawt_lrg_take(rh.list, clawt_lrg_empty_state(
            "No rehearsals yet",
            "Rehearse a brief, a routine, a trigger or a task to see what "
            "it would do, with nothing leaving the fleet."));
        clawt_lrg_app_wake(app);
        return;
    }

    for (i = 0; i < rows->len; i++)
        clawt_lrg_take(rh.list, rehearsal_card(app,
                                               g_ptr_array_index(rows, i)));

    clawt_lrg_app_wake(app);
}

static void
on_list(ClawtLrgApp *app, JsonNode *reply, const GError *error,
        gpointer user_data)
{
    (void)error;

    if (GPOINTER_TO_UINT(user_data) != rh.list_seq || rh.list == NULL)
        return;

    g_clear_pointer(&rh.cached, json_node_unref);

    if (reply != NULL)
        rh.cached = json_node_ref(reply);

    draw_list(app);
}

static void
ask_list(ClawtLrgApp *app, ClawtLrgRequestFlags flags)
{
    if (rh.list == NULL)
        return;

    rh.list_seq++;
    clawt_lrg_request(app, "rehearsal.list", NULL, flags, on_list,
                      GUINT_TO_POINTER(rh.list_seq), NULL);
}

/* ── Events ───────────────────────────────────────────────────────── */

static gboolean
on_refresh_due(gpointer user_data)
{
    ClawtLrgApp *app = user_data;

    rh.pending = FALSE;

    if (app->page == CLAWT_PAGE_REHEARSALS) {
        ask_list(app, CLAWT_LRG_QUIET);
        ask_report(app, CLAWT_LRG_QUIET);
    }

    return G_SOURCE_REMOVE;
}

/*
 * One delayed read for a burst of events.  The source is attached
 * through the app so it is destroyed with it, never firing into a freed
 * app.
 */
static void
schedule_refresh(ClawtLrgApp *app)
{
    GSource *source;

    if (rh.pending)
        return;

    rh.pending = TRUE;
    source = g_timeout_source_new(REHEARSALS_REFRESH_DELAY_MS);
    g_source_set_callback(source, on_refresh_due, app, NULL);
    clawt_lrg_app_attach(app, source);
    g_source_unref(source);
}

/* ── The page ─────────────────────────────────────────────────────── */

static void
on_rehearse_clicked(LrgButton *button, gpointer user_data)
{
    (void)button;

    clawt_lrg_rehearse_form(user_data, NULL);
}

static LrgWidget *
build(ClawtLrgApp *app)
{
    LrgWidget *page = clawt_lrg_page_new(
        "Rehearsals",
        "Work run against throwaway copies of the agents, and what would "
        "have happened");
    LrgWidget *body = clawt_lrg_vbox(8.0f);
    LrgScrollBox *scroll = lrg_scroll_box_new();

    clawt_lrg_take(clawt_lrg_page_toolbar(page),
                   clawt_lrg_button("Rehearse\342\200\246", "primary",
                                    G_CALLBACK(on_rehearse_clicked), app));

    clawt_lrg_take(body, clawt_lrg_paragraph(
        "Reads run for real. A message, a connector's write, a command on "
        "the host or a click on a screen is recorded with what it would "
        "have sent and never made. Those lines are highlighted.", "muted"));

    rh.list = clawt_lrg_vbox(8.0f);
    clawt_lrg_add(body, rh.list);
    g_object_unref(rh.list);

    clawt_lrg_take(body, clawt_lrg_section("Report"));
    rh.heading = clawt_lrg_paragraph("Choose a rehearsal to read its report.",
                                     "mono");
    clawt_lrg_add(body, rh.heading);
    g_object_unref(rh.heading);

    /*
     * The report scrolls on its own, both ways: a stubbed call's line
     * carries what it would have sent, wider than the page, and a long
     * rehearsal's report is longer than the window.
     */
    rh.report = clawt_lrg_vbox(0.0f);
    lrg_widget_add_class(rh.report, "clawt-terminal");
    lrg_scroll_box_set_hscroll(scroll, TRUE);
    lrg_scroll_box_set_vscroll(scroll, TRUE);
    lrg_scroll_box_set_kinetic(scroll, TRUE);
    lrg_scroll_box_set_child(scroll, rh.report);
    g_object_unref(rh.report);
    lrg_widget_set_min_size(LRG_WIDGET(scroll), 0.0f,
                            REHEARSALS_REPORT_HEIGHT * (gfloat)app->scale);
    clawt_lrg_add(body, LRG_WIDGET(scroll));
    g_object_unref(scroll);

    clawt_lrg_take(clawt_lrg_page_body(page), body);

    return page;
}

static void
refresh(ClawtLrgApp *app)
{
    ask_list(app, CLAWT_LRG_REQUEST_NONE);
    ask_report(app, CLAWT_LRG_QUIET);
}

static void
event(ClawtLrgApp *app, ClawtEvent *ev)
{
    const gchar *kind = clawt_event_get_kind(ev);
    const gchar *subject = clawt_event_get_subject(ev);

    if (kind == NULL || !g_str_has_prefix(kind, "rehearsal."))
        return;

    /* removed elsewhere: its report is gone, so stop asking for it */
    if (g_strcmp0(kind, "rehearsal.deleted") == 0 &&
        g_strcmp0(subject, rh.selected) == 0)
        g_clear_pointer(&rh.selected, g_free);

    if (app->page != CLAWT_PAGE_REHEARSALS || rh.list == NULL)
        return;

    schedule_refresh(app);
}

static const ClawtLrgPage page_impl = {
    CLAWT_PAGE_REHEARSALS, build, refresh, event
};

const ClawtLrgPage *
clawt_lrg_rehearsals_page(void)
{
    return &page_impl;
}
