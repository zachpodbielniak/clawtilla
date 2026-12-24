/*
 * lrg-tasks.c - The Tasks page (mirrors clients/gtk/gtk-tasks.c)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What has been delegated, to whom, and whether it is still going.
 *
 * Drawn as a tree, each task under the one that handed it on (the
 * `parent` member), as nested cards indented by depth.  GTK draws the
 * same rows flat; a chain of delegations read flat is a list of
 * strangers, and the shape is the thing a person is usually asking
 * about -- which piece of the work is the one that stalled.  Nested
 * cards rather than an LrgTreeView because a row here is several lines
 * of variable height (the prompt, a progress note, a Cancel button),
 * and the tree view draws fixed-height rows.
 */

#include "clawt-lrg.h"
#include "clawt-lrg-work-model.h"
#include "clawt-lrg-settings-model.h"

/* how far each level of delegation is indented */
#define TASK_INDENT (28.0f)

typedef struct {
    ClawtLrgApp *app;
    LrgWidget   *list;
    guint        seq;

    /* what both lists cover: clawt_task_list_caption() */
    LrgWidget   *since;

    /*
     * The "Problems to look at" section above the tasks, its own
     * request generation, and the two settings controls the Save button
     * reads.
     */
    LrgWidget   *incidents;
    guint        incident_seq;
    LrgWidget   *incidents_enabled;
    LrgWidget   *incidents_to;
    gboolean     saved_enabled;     /* what the two above were drawn with */
    gchar       *saved_to;
    guint        incidents_fleet;
} Tasks;

static Tasks tasks;

static void refresh_list(ClawtLrgApp *app, ClawtLrgRequestFlags flags);

static void
on_cancelled(ClawtLrgApp *app, JsonNode *reply, const GError *error,
             gpointer user_data)
{
    JsonObject *root = clawt_ipc_reply_object(reply);
    gint64 cancelled;
    g_autofree gchar *text = NULL;

    if (root == NULL)
        return;

    cancelled = clawt_ipc_payload_int(root, "cancelled", 0);
    text = (cancelled == 1)
        ? g_strdup("Cancelled")
        : g_strdup_printf("Cancelled %" G_GINT64_FORMAT " tasks", cancelled);
    clawt_lrg_toast(app, text);
    refresh_list(app, CLAWT_LRG_QUIET);
}

static void
on_cancel_confirmed(ClawtLrgApp *app, gpointer user_data)
{
    clawt_lrg_request(app, "task.cancel",
                      clawt_ipc_payload_new("task", user_data, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_cancelled, NULL, NULL);
}

/*
 * Asked first, because cancelling cascades: everything the task handed
 * on is cancelled with it, and the delegating agent is told it was
 * cancelled over its head.
 */
static void
on_cancel_clicked(LrgButton *button, gpointer user_data)
{
    const gchar *id = g_object_get_data(G_OBJECT(button), "task-id");

    if (id == NULL)
        return;

    clawt_lrg_confirm(tasks.app, "Cancel this task?",
                      "It stops, and so does everything it handed on. The "
                      "agent that delegated it is told.",
                      "Cancel task", TRUE, on_cancel_confirmed, g_strdup(id),
                      g_free);
}

/*
 * Opens the room a task runs in when it was delegated with `thread:
 * new`: the work is not in the conversation the two agents share, so
 * this is the only way from the task to the transcript it came out of.
 * Copied off the button first, because selecting a room redraws this
 * page and frees the button.
 */
static void
on_open_room_clicked(LrgButton *button, gpointer user_data)
{
    g_autofree gchar *room = g_strdup(
        g_object_get_data(G_OBJECT(button), "room-id"));

    (void)user_data;

    if (room != NULL)
        clawt_lrg_select_room(tasks.app, room);
}

static void refresh_incidents(ClawtLrgApp *app, ClawtLrgRequestFlags flags);

static void
on_retried(ClawtLrgApp *app, JsonNode *reply, const GError *error,
           gpointer user_data)
{
    JsonObject *root = clawt_ipc_reply_object(reply);

    if (root == NULL)
        return;

    clawt_lrg_toast(app, clawt_ipc_payload_boolean(root, "rerun", FALSE)
                         ? "Running the routine again"
                         : "Queued for its assignee again");
    refresh_list(app, CLAWT_LRG_QUIET);
    refresh_incidents(app, CLAWT_LRG_QUIET);
}

/*
 * Sends a failed or stalled run round again.  The button carries the key
 * its row had -- `task` on a task card, `incident` on an incident card,
 * so a routine that never made a task can still be retried.
 */
static void
on_retry_clicked(LrgButton *button, gpointer user_data)
{
    const gchar *key = g_object_get_data(G_OBJECT(button), "retry-key");
    const gchar *id = g_object_get_data(G_OBJECT(button), "retry-id");

    if (key == NULL || id == NULL)
        return;

    clawt_lrg_request(tasks.app, "task.retry",
                      clawt_ipc_payload_new(key, id, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_retried, NULL, NULL);
}

static LrgWidget *
retry_button(const gchar *key, const gchar *id)
{
    LrgWidget *retry = clawt_lrg_button("Retry", "flat",
                                        G_CALLBACK(on_retry_clicked), NULL);

    g_object_set_data(G_OBJECT(retry), "retry-key", (gpointer)key);
    g_object_set_data_full(G_OBJECT(retry), "retry-id", g_strdup(id),
                           g_free);

    return retry;
}

static void
on_incidents_saved(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                   gpointer user_data)
{
    if (clawt_ipc_reply_object(reply) == NULL)
        return;

    clawt_lrg_toast(app, "Saved");
    refresh_incidents(app, CLAWT_LRG_QUIET);
}

static void
on_incidents_save(LrgButton *button, gpointer user_data)
{
    JsonObject *payload;
    JsonNode *node;
    const gchar *to;

    if (tasks.incidents_enabled == NULL || tasks.incidents_to == NULL)
        return;

    payload = json_object_new();
    json_object_set_boolean_member(
        payload, "enabled",
        clawt_lrg_switch_active(tasks.incidents_enabled));
    to = clawt_lrg_combo_id(tasks.incidents_to);

    if (to != NULL)
        json_object_set_string_member(payload, "to", to);

    node = json_node_new(JSON_NODE_OBJECT);
    json_node_take_object(node, payload);

    clawt_lrg_request(tasks.app, "incident.configure", node,
                      CLAWT_LRG_REQUEST_NONE, on_incidents_saved, NULL, NULL);
}

/*
 * What became of an incident's report, in one line: who has it, who it
 * is waiting for, or why nobody was given it.
 */
static gchar *
incident_status(JsonObject *incident)
{
    const gchar *recipient = clawt_ipc_payload_string(incident, "recipient");
    const gchar *note = clawt_ipc_payload_string(incident, "note");
    const gchar *retried_by = clawt_ipc_payload_string(incident,
                                                       "retried_by");
    gint64 occurrences = clawt_ipc_payload_int(incident, "occurrences", 1);
    g_autoptr(GString) out = g_string_new(NULL);

    if (note != NULL)
        g_string_append_printf(out, "Recorded for you: %s", note);
    else if (clawt_ipc_payload_boolean(incident, "queued", FALSE) &&
             recipient != NULL)
        g_string_append_printf(out, "Waiting for %s to finish a turn",
                               recipient);
    else if (recipient != NULL)
        g_string_append_printf(out, "Reported to %s", recipient);
    else
        g_string_append(out, "Not reported yet");

    if (occurrences > 1)
        g_string_append_printf(out, " \302\267 broke %" G_GINT64_FORMAT
                               " times", occurrences);

    if (retried_by != NULL)
        g_string_append_printf(out, " \302\267 last retried by %s",
                               g_strcmp0(retried_by, "user") == 0
                               ? "you" : retried_by);

    return g_string_free(g_steal_pointer(&out), FALSE);
}

static LrgWidget *
incident_card(JsonObject *incident)
{
    const gchar *reason = clawt_ipc_payload_string(incident, "reason");
    g_autofree gchar *title = g_strdup_printf(
        "%s's run %s",
        clawt_ipc_payload_string(incident, "agent") != NULL
            ? clawt_ipc_payload_string(incident, "agent") : "?",
        clawt_ipc_payload_string(incident, "kind_label") != NULL
            ? clawt_ipc_payload_string(incident, "kind_label") : "broke");
    g_autofree gchar *status = incident_status(incident);
    LrgWidget *body = clawt_lrg_vbox(6.0f);
    LrgWidget *row = clawt_lrg_row(title, NULL);
    const gchar *kind = clawt_ipc_payload_string(incident, "kind");

    clawt_lrg_row_add_suffix(row, clawt_lrg_badge(kind != NULL ? kind : "?",
                                                  "bad"));

    if (clawt_ipc_payload_boolean(incident, "retryable", FALSE))
        clawt_lrg_row_add_suffix(
            row, retry_button("incident",
                              clawt_ipc_payload_string(incident, "id")));

    clawt_lrg_take(body, row);

    if (reason != NULL && *reason != '\0')
        clawt_lrg_take(body, clawt_lrg_paragraph(reason, "muted"));

    clawt_lrg_take(body, clawt_lrg_paragraph(status, "caption"));

    return clawt_lrg_card(body);
}

/*
 * The "Problems to look at" section: who hears about a broken run, and
 * each open incident.  The settings sit with the incidents, as in the
 * GTK and web clients, because "who was told about this" is asked while
 * looking at one.
 */
static void
on_incidents(ClawtLrgApp *app, JsonNode *reply, const GError *error,
             gpointer user_data)
{
    JsonObject *root = clawt_ipc_reply_object(reply);
    JsonArray *incidents;
    g_autoptr(GPtrArray) ids = g_ptr_array_new();
    g_autoptr(GPtrArray) labels = g_ptr_array_new();
    LrgWidget *form;
    LrgWidget *save;
    gboolean enabled;
    g_autofree gchar *to = NULL;
    guint i;

    if (GPOINTER_TO_UINT(user_data) != tasks.incident_seq ||
        tasks.incidents == NULL)
        return;

    /* not read this time: what is up is still the last answer there was */
    if (root == NULL && tasks.incidents_fleet == app->fleet)
        return;

    /*
     * Every task that moves reads this section again, so a choice made
     * and not saved yet is carried into the controls that replace the
     * ones it was made in.  Only what differs from what was drawn is
     * somebody's choice; the rest is the daemon's to change.
     */
    enabled = clawt_ipc_payload_boolean(root, "enabled", TRUE);
    to = g_strdup(clawt_ipc_payload_string(root, "to"));

    if (tasks.incidents_enabled != NULL &&
        tasks.incidents_fleet == app->fleet) {
        gboolean chosen = clawt_lrg_switch_active(tasks.incidents_enabled);
        const gchar *chosen_to = clawt_lrg_combo_id(tasks.incidents_to);
        gboolean read_enabled = enabled;
        g_autofree gchar *read_to = g_strdup(to);

        if (chosen != tasks.saved_enabled)
            enabled = chosen;

        if (g_strcmp0(chosen_to, tasks.saved_to) != 0) {
            g_free(to);
            to = g_strdup(chosen_to);
        }

        tasks.saved_enabled = read_enabled;
        g_free(tasks.saved_to);
        tasks.saved_to = g_steal_pointer(&read_to);
    } else {
        tasks.saved_enabled = enabled;
        g_free(tasks.saved_to);
        tasks.saved_to = g_strdup(to);
    }

    clawt_lrg_clear(tasks.incidents);
    tasks.incidents_enabled = NULL;
    tasks.incidents_to = NULL;
    tasks.incidents_fleet = app->fleet;

    if (root == NULL)
        return;

    clawt_lrg_take(tasks.incidents, clawt_lrg_section("Problems to look at"));

    /* The recipients, walked from the library rather than named here. */
    for (i = 0; i < clawt_incident_recipient_count(); i++) {
        ClawtIncidentRecipient value = clawt_incident_recipient_nth(i);

        g_ptr_array_add(ids, (gpointer)clawt_incident_recipient_nick(value));
        g_ptr_array_add(labels,
                        (gpointer)clawt_incident_recipient_label(value));
    }

    g_ptr_array_add(ids, NULL);
    g_ptr_array_add(labels, NULL);

    form = clawt_lrg_form_new();
    tasks.incidents_enabled = clawt_lrg_switch(
        "Report broken runs", enabled);
    clawt_lrg_form_add(form, "Report", tasks.incidents_enabled,
                       "Failed, stalled and unstartable runs, and routines "
                       "that did not run");
    tasks.incidents_to = clawt_lrg_combo(
        (const gchar *const *)ids->pdata,
        (const gchar *const *)labels->pdata, to);
    clawt_lrg_form_add(form, "Who hears about them", tasks.incidents_to,
                       "Reports go to the room called Problems to look at, "
                       "one per team");
    save = clawt_lrg_button("Save", "primary",
                            G_CALLBACK(on_incidents_save), NULL);
    clawt_lrg_form_add(form, NULL, save, NULL);
    clawt_lrg_take(tasks.incidents, form);

    incidents = json_object_has_member(root, "incidents")
                ? json_object_get_array_member(root, "incidents") : NULL;

    if (incidents == NULL || json_array_get_length(incidents) == 0) {
        clawt_lrg_take(tasks.incidents,
                       clawt_lrg_paragraph("Nothing has broken.", "muted"));
        return;
    }

    for (i = 0; i < json_array_get_length(incidents); i++) {
        LrgWidget *card = incident_card(
            json_array_get_object_element(incidents, i));

        clawt_lrg_appear(app, card, i);
        clawt_lrg_take(tasks.incidents, card);
    }
}

static void
refresh_incidents(ClawtLrgApp *app, ClawtLrgRequestFlags flags)
{
    if (tasks.incidents == NULL)
        return;

    tasks.incident_seq++;
    clawt_lrg_request(app, "incident.list", NULL, flags, on_incidents,
                      GUINT_TO_POINTER(tasks.incident_seq), NULL);
}

/* ── The operator's own tasks ────────────────────────────────────── */

/*
 * What the three dialogs read back: the controls, and the task they are
 * about.  Freed with the dialog.
 */
typedef struct {
    gchar     *task_id;
    LrgWidget *title;
    LrgWidget *prompt;
    LrgWidget *agent;
    LrgWidget *after;
    LrgWidget *repo;
    LrgWidget *comment;
} TaskForm;

static void
task_form_free(gpointer data)
{
    TaskForm *form = data;

    g_free(form->task_id);
    g_free(form);
}

/*
 * The agent picker, from the fleet as the window last read it.  With
 * @with_nobody the first choice is the backlog.
 */
static LrgWidget *
agent_combo(ClawtLrgApp *app, gboolean with_nobody)
{
    JsonArray *agents = clawt_lrg_settings_member_array(
        clawt_ipc_reply_object(app->agents), "agents");
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);
    guint i;

    if (with_nobody) {
        g_ptr_array_add(ids, g_strdup(""));
        g_ptr_array_add(labels, g_strdup("Nobody yet (the backlog)"));
    }

    for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
        JsonObject *agent = json_array_get_object_element(agents, i);
        const gchar *id = clawt_ipc_payload_string(agent, "id");
        const gchar *name = clawt_ipc_payload_string(agent, "name");

        if (id == NULL)
            continue;

        g_ptr_array_add(ids, g_strdup(id));
        g_ptr_array_add(labels, g_strdup(name != NULL ? name : id));
    }

    g_ptr_array_add(ids, NULL);
    g_ptr_array_add(labels, NULL);

    return clawt_lrg_combo((const gchar *const *)ids->pdata,
                           (const gchar *const *)labels->pdata,
                           with_nobody ? "" : NULL);
}

static void
on_task_done(ClawtLrgApp *app, JsonNode *reply, const GError *error,
             gpointer user_data)
{
    if (reply == NULL)
        return;

    clawt_lrg_toast(app, user_data);
    refresh_list(app, CLAWT_LRG_QUIET);
}

static gboolean
on_new_task_response(ClawtLrgApp *app, LrgDialog *dialog, gint response,
                     gpointer user_data)
{
    TaskForm *form = user_data;
    g_autofree gchar *prompt = clawt_lrg_editor_text(form->prompt);
    const gchar *title = clawt_lrg_entry_text(form->title);
    const gchar *agent = clawt_lrg_combo_id(form->agent);
    const gchar *after = clawt_lrg_entry_text(form->after);
    const gchar *repo = clawt_lrg_entry_text(form->repo);

    (void)response;

    if (prompt == NULL || *g_strstrip(prompt) == '\0') {
        clawt_lrg_toast(app, "Say what the task is first");
        return FALSE;
    }

    if (agent != NULL && *agent == '\0')
        agent = NULL;

    return clawt_lrg_dialog_request(app, dialog, "task.create",
                      clawt_ipc_payload_new(
                          "prompt", prompt,
                          "title", (title != NULL && *title != '\0')
                              ? title : NULL,
                          "agent", agent,
                          "after", (after != NULL && *after != '\0')
                              ? after : NULL,
                          "repo", (repo != NULL && *repo != '\0')
                              ? repo : NULL, NULL),
                      on_task_done,
                      (agent != NULL)
                          ? (gpointer)"Created, and handed over"
                          : (gpointer)"On the backlog -- assign it when you "
                                      "know who",
                      NULL);
}

/*
 * A task the operator writes down: what, optionally a title, and who --
 * or nobody yet, which puts it on the backlog.
 */
static void
on_new_task_clicked(LrgButton *button, gpointer user_data)
{
    TaskForm *form = g_new0(TaskForm, 1);
    LrgWidget *content = clawt_lrg_form_new();

    (void)button;
    (void)user_data;

    form->title = clawt_lrg_entry(NULL, "Fix the export");
    form->prompt = clawt_lrg_editor("", NULL);
    form->agent = agent_combo(tasks.app, TRUE);
    clawt_lrg_form_add(content, "Title (optional)", form->title, NULL);
    clawt_lrg_form_add(content, "What to do", form->prompt,
                       "Write it so it stands alone: the agent reads this "
                       "and nothing else about why it is wanted.");
    clawt_lrg_form_add(content, "Who does it", form->agent, NULL);
    form->after = clawt_lrg_entry(NULL, "task-01m..., task-01m...");
    clawt_lrg_form_add(content, "Wait for (task ids)", form->after,
                       "Held until these complete, then handed over.");
    form->repo = clawt_lrg_entry(NULL, "/home/you/src/project");
    clawt_lrg_form_add(content,
                       "Repository (absolute host path, for a checkout of "
                       "its own)", form->repo, NULL);

    g_object_unref(clawt_lrg_dialog(tasks.app, "New task", NULL, content,
                                    "Create", FALSE, on_new_task_response,
                                    form, task_form_free));
    g_object_unref(content);
}

static gboolean
on_assign_response(ClawtLrgApp *app, LrgDialog *dialog, gint response,
                   gpointer user_data)
{
    TaskForm *form = user_data;
    const gchar *agent = clawt_lrg_combo_id(form->agent);

    (void)dialog;
    (void)response;

    if (agent == NULL || *agent == '\0')
        return FALSE;

    return clawt_lrg_dialog_request(app, dialog, "task.assign",
                      clawt_ipc_payload_new("task", form->task_id,
                                            "agent", agent, NULL),
                      on_task_done, (gpointer)"Assigned", NULL);
}

/* Takes a task off the backlog: pick who does it. */
static void
on_assign_clicked(LrgButton *button, gpointer user_data)
{
    TaskForm *form = g_new0(TaskForm, 1);
    LrgWidget *content = clawt_lrg_form_new();

    (void)user_data;

    form->task_id = g_strdup(g_object_get_data(G_OBJECT(button), "task-id"));
    form->agent = agent_combo(tasks.app, FALSE);
    clawt_lrg_form_add(content, "Who does it", form->agent,
                       "The work goes to them now, from you, with the "
                       "task's id.");

    g_object_unref(clawt_lrg_dialog(tasks.app, "Assign", NULL, content,
                                    "Assign", FALSE, on_assign_response,
                                    form, task_form_free));
    g_object_unref(content);
}

static gboolean
on_comment_response(ClawtLrgApp *app, LrgDialog *dialog, gint response,
                    gpointer user_data)
{
    TaskForm *form = user_data;
    g_autofree gchar *text = clawt_lrg_editor_text(form->comment);

    (void)dialog;
    (void)response;

    if (text == NULL || *g_strstrip(text) == '\0')
        return TRUE;

    return clawt_lrg_dialog_request(app, dialog, "task.comment",
                      clawt_ipc_payload_new("task", form->task_id,
                                            "text", text, NULL),
                      on_task_done, (gpointer)"Noted on the task", NULL);
}

static LrgWidget *task_button(const gchar *label, const gchar *task_id,
                              GCallback callback);

/* ── Why? (VENTURE #149) ─────────────────────────────────────────── */

/* What a Changes dialog needs to ask why: the task, its diff, the view. */
typedef struct {
    gchar     *task_id;
    gchar     *diff;
    LrgWidget *view;   /* ref */
} DiffWhy;

static void
diff_why_free(gpointer data)
{
    DiffWhy *why = data;

    g_free(why->task_id);
    g_free(why->diff);
    g_clear_object(&why->view);
    g_free(why);
}

/*
 * A hop's link.  Copied off the button first: following it redraws the
 * page the button is on.
 */
static void
on_why_link_clicked(LrgButton *button, gpointer user_data)
{
    g_autofree gchar *what = g_strdup(g_object_get_data(G_OBJECT(button),
                                                        "what"));
    g_autofree gchar *target = g_strdup(g_object_get_data(G_OBJECT(button),
                                                          "target"));

    (void)user_data;

    if (g_strcmp0(what, "task") == 0)
        clawt_lrg_tasks_show(tasks.app, target);
    else if (g_strcmp0(what, "room") == 0)
        clawt_lrg_select_room(tasks.app, target);
    else
        clawt_lrg_select_agent(tasks.app, target);
}

static void
add_why_link(LrgWidget *row, const gchar *what, const gchar *target,
             const gchar *label)
{
    LrgWidget *button;

    if (target == NULL)
        return;

    button = clawt_lrg_button(label, "flat", G_CALLBACK(on_why_link_clicked),
                              NULL);
    g_object_set_data_full(G_OBJECT(button), "what", g_strdup(what), g_free);
    g_object_set_data_full(G_OBJECT(button), "target", g_strdup(target),
                           g_free);
    clawt_lrg_row_add_suffix(row, button);
}

static gboolean
on_why_closed(ClawtLrgApp *app, LrgDialog *dialog, gint response,
              gpointer user_data)
{
    (void)app;
    (void)dialog;
    (void)response;
    (void)user_data;

    return TRUE;
}

/*
 * provenance.why's answer: a heading per commit, a row per hop -- its
 * label and text, from the member names docs/ipc-protocol.org documents
 * -- with a button to each place the hop names, then the notes.  A room
 * opens at its latest messages: the client has no way to scroll to one.
 */
static void
on_why_reply(ClawtLrgApp *app, JsonNode *reply, const GError *error,
             gpointer user_data)
{
    const gchar *where = user_data;
    LrgWidget *box;
    JsonObject *root;
    JsonArray *answers;
    guint i;

    (void)error;

    if (reply == NULL)
        return;

    root = json_node_get_object(reply);
    answers = json_object_has_member(root, "answers")
        ? json_object_get_array_member(root, "answers") : NULL;
    box = clawt_lrg_vbox(6.0f);

    for (i = 0; answers != NULL && i < json_array_get_length(answers); i++) {
        JsonObject *answer = json_array_get_object_element(answers, i);
        JsonObject *commit = json_object_has_member(answer, "commit")
            ? json_object_get_object_member(answer, "commit") : NULL;
        JsonArray *hops = json_object_has_member(answer, "hops")
            ? json_object_get_array_member(answer, "hops") : NULL;
        JsonArray *checks = json_object_has_member(answer, "checks")
            ? json_object_get_array_member(answer, "checks") : NULL;
        g_autofree gchar *heading = NULL;
        guint j;

        heading = commit != NULL
            ? g_strdup_printf("%s  \"%s\"",
                              clawt_ipc_payload_string(commit, "short"),
                              clawt_ipc_payload_string(commit, "summary"))
            : g_strdup("Not committed");
        clawt_lrg_take(box, clawt_lrg_label(heading, "heading"));

        if (clawt_ipc_payload_string(answer, "said") != NULL)
            clawt_lrg_take(box, clawt_lrg_paragraph(
                clawt_ipc_payload_string(answer, "said"), "caption"));

        for (j = 0; hops != NULL && j < json_array_get_length(hops); j++) {
            JsonObject *hop = json_array_get_object_element(hops, j);
            LrgWidget *row = clawt_lrg_row(
                clawt_ipc_payload_string(hop, "label"),
                clawt_ipc_payload_string(hop, "text"));

            add_why_link(row, "task", clawt_ipc_payload_string(hop, "task"),
                         "Task");
            add_why_link(row, "room", clawt_ipc_payload_string(hop, "room"),
                         "Room");
            add_why_link(row, "agent", clawt_ipc_payload_string(hop, "agent"),
                         "Agent");
            clawt_lrg_take(box, row);
        }

        for (j = 0; checks != NULL && j < json_array_get_length(checks); j++)
            clawt_lrg_take(box, clawt_lrg_paragraph(
                json_array_get_string_element(checks, j), "caption"));
    }

    g_object_unref(clawt_lrg_dialog(app, "Why?", where, box, "Close", FALSE,
                                    on_why_closed, NULL, NULL));
    g_object_unref(box);
}

/*
 * The Changes dialog's Why?: the line the caret is on, when it is a line
 * of a file.  The dialog stays up, so another line can be asked about.
 */
static gboolean
on_diff_why(ClawtLrgApp *app, LrgDialog *dialog, gint response,
            gpointer user_data)
{
    DiffWhy *why = user_data;
    g_autofree gchar *path = NULL;
    g_autofree gchar *line_text = NULL;
    guint caret = 0;
    guint line = 0;

    (void)dialog;
    (void)response;

    lrg_text_editor_get_cursor(LRG_TEXT_EDITOR(why->view), &caret, NULL);

    if (!clawt_provenance_diff_locate(why->diff, caret, &path, &line)) {
        clawt_lrg_toast(app, "Put the caret on a line of a file, then Why?");
        return FALSE;
    }

    line_text = g_strdup_printf("%u", line);
    clawt_lrg_request(app, "provenance.why",
                      clawt_ipc_payload_new("task", why->task_id,
                                            "path", path,
                                            "line", line_text, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_why_reply,
                      g_strdup_printf("%s:%u", path, line), g_free);
    return FALSE;
}

/*
 * The diff arrives: shown read-only, with Why? for the line the caret is
 * on (select it, then copy, as in any editor).
 */
static void
on_diff_reply(ClawtLrgApp *app, JsonNode *reply, const GError *error,
              gpointer user_data)
{
    g_autoptr(GString) text = g_string_new(NULL);
    JsonObject *object;
    JsonArray *untracked;
    DiffWhy *why;
    guint i;

    (void)error;

    if (reply == NULL)
        return;

    object = json_node_get_object(reply);
    g_string_append(text, clawt_ipc_payload_string(object, "diff") != NULL
                              ? clawt_ipc_payload_string(object, "diff") : "");

    untracked = json_object_has_member(object, "untracked")
        ? json_object_get_array_member(object, "untracked") : NULL;
    for (i = 0; untracked != NULL && i < json_array_get_length(untracked); i++)
        g_string_append_printf(text, "new, not yet added: %s\n",
                               json_array_get_string_element(untracked, i));

    if (text->len == 0)
        g_string_append(text, "No changes yet.\n");

    why = g_new0(DiffWhy, 1);
    why->task_id = g_strdup(user_data);
    why->diff = g_strdup(clawt_ipc_payload_string(object, "diff") != NULL
                             ? clawt_ipc_payload_string(object, "diff") : "");
    why->view = clawt_lrg_editor(text->str, NULL);
    lrg_text_editor_set_read_only(LRG_TEXT_EDITOR(why->view), TRUE);
    lrg_widget_add_class(why->view, "clawt-terminal");
    lrg_widget_set_min_size(why->view, 520.0f, 160.0f);

    g_object_unref(clawt_lrg_dialog(app, "Changes",
        json_object_get_boolean_member_with_default(object, "truncated",
                                                    FALSE)
            ? "Cut short: read the rest in the checkout. Put the caret on a "
              "line of a file and press Why? to see who wrote it."
            : "What the task's checkout changed. Put the caret on a line of "
              "a file and press Why? to see who wrote it.",
        why->view, "Why?", FALSE, on_diff_why, why,
        diff_why_free));
}

static void
on_changes_clicked(LrgButton *button, gpointer user_data)
{
    const gchar *task_id = g_object_get_data(G_OBJECT(button), "task-id");

    (void)user_data;

    clawt_lrg_request(tasks.app, "task.diff",
                      clawt_ipc_payload_new("task", task_id, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_diff_reply,
                      g_strdup(task_id), g_free);
}

/*
 * Rehearse (VENTURE #148): the task's prompt and the words that asked
 * for it, given again to a throwaway copy of its assignee, with
 * everything that would leave the fleet stubbed.  The id is copied off
 * the button: the toast's redraw can free it.
 */
static void
on_rehearse_clicked(LrgButton *button, gpointer user_data)
{
    g_autofree gchar *task_id = g_strdup(
        g_object_get_data(G_OBJECT(button), "task-id"));

    (void)user_data;

    if (task_id != NULL)
        clawt_lrg_rehearse(tasks.app, "task_id", task_id);
}

static void
on_remove_checkout_clicked(LrgButton *button, gpointer user_data)
{
    const gchar *task_id = g_object_get_data(G_OBJECT(button), "task-id");

    (void)user_data;

    clawt_lrg_request(tasks.app, "task.checkout_remove",
                      clawt_ipc_payload_new("task", task_id, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_task_done,
                      (gpointer)"Checkout removed; its branch is kept", NULL);
}

static void
on_venture_open_clicked(LrgButton *button, gpointer user_data)
{
    const gchar *url = g_object_get_data(G_OBJECT(button), "url");

    (void)user_data;

    clawt_lrg_open_uri(tasks.app, url);
}

static void
on_venture_retry_clicked(LrgButton *button, gpointer user_data)
{
    const gchar *task_id = g_object_get_data(G_OBJECT(button), "task-id");

    (void)user_data;

    clawt_lrg_request(tasks.app, "task.venture_retry",
                      clawt_ipc_payload_new("task", task_id, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_task_done,
                      (gpointer)"Sending to VENTURE again", NULL);
}

static void
on_review_clicked(LrgButton *button, gpointer user_data)
{
    const gchar *task_id = g_object_get_data(G_OBJECT(button), "task-id");
    const gchar *verdict = g_object_get_data(G_OBJECT(button), "verdict");
    LrgWidget *editor = g_object_get_data(G_OBJECT(button), "editor");
    g_autofree gchar *notes = (editor != NULL)
        ? clawt_lrg_editor_text(editor) : NULL;

    (void)user_data;

    if (g_strcmp0(verdict, "changes") == 0 &&
        (notes == NULL || *g_strstrip(notes) == '\0')) {
        clawt_lrg_toast(tasks.app,
                        "Write what to change in the comment box first");
        return;
    }

    clawt_lrg_request(tasks.app, "task.review",
                      clawt_ipc_payload_new("task", task_id,
                                            "verdict", verdict,
                                            "notes", notes, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_task_done,
                      g_strcmp0(verdict, "accept") == 0
                          ? (gpointer)"Accepted"
                          : (gpointer)"Sent back with your notes", NULL);
}

static void
on_link_clicked(LrgButton *button, gpointer user_data)
{
    const gchar *task_id = g_object_get_data(G_OBJECT(button), "task-id");
    LrgWidget *entry = g_object_get_data(G_OBJECT(button), "entry");
    const gchar *blocker = (entry != NULL) ? clawt_lrg_entry_text(entry)
                                           : NULL;

    (void)user_data;

    if (blocker == NULL || *blocker == '\0')
        return;

    clawt_lrg_request(tasks.app, "task.link",
                      clawt_ipc_payload_new("task", task_id, "after", blocker,
                                            NULL),
                      CLAWT_LRG_REQUEST_NONE, on_task_done,
                      (gpointer)"It waits for that task now", NULL);
}

static void
on_unlink_clicked(LrgButton *button, gpointer user_data)
{
    const gchar *task_id = g_object_get_data(G_OBJECT(button), "task-id");
    const gchar *blocker = g_object_get_data(G_OBJECT(button), "blocker");

    (void)user_data;

    clawt_lrg_request(tasks.app, "task.unlink",
                      clawt_ipc_payload_new("task", task_id, "after", blocker,
                                            NULL),
                      CLAWT_LRG_REQUEST_NONE, on_task_done,
                      (gpointer)"No longer waits for it", NULL);
}

/* One line of a thread or a history: who or what, when, the text. */
static LrgWidget *
dated_line(const gchar *title, gint64 at, const gchar *body)
{
    LrgWidget *box = clawt_lrg_vbox(2.0f);
    g_autoptr(GDateTime) when = (at > 0)
        ? g_date_time_new_from_unix_local(at) : NULL;
    g_autofree gchar *stamp = (when != NULL)
        ? g_date_time_format(when, "%-d %b %H:%M") : g_strdup("");
    g_autofree gchar *heading = g_strdup_printf("%s \302\267 %s", title,
                                                stamp);

    clawt_lrg_take(box, clawt_lrg_label(heading, "caption"));

    if (body != NULL && *body != '\0')
        clawt_lrg_take(box, clawt_lrg_paragraph(body, NULL));

    return box;
}

typedef struct {
    gchar *other_id;
    gchar *first_text;
    gboolean handed_on;
} BestOfPair;

static void
best_of_pair_free(gpointer data)
{
    BestOfPair *pair = data;

    if (pair == NULL)
        return;

    g_free(pair->other_id);
    g_free(pair->first_text);
    g_free(pair);
}

/* The first request's destroy.  Once the callback has handed the pair
 * to the second request, that request's destroy is the one that frees. */
static void
best_of_pair_free_unless_handed(gpointer data)
{
    BestOfPair *pair = data;

    if (pair == NULL || pair->handed_on)
        return;

    best_of_pair_free(pair);
}

static gchar *
best_of_diff_body(JsonNode *reply)
{
    g_autoptr(GString) text = g_string_new(NULL);
    JsonObject *object;
    JsonArray *untracked;
    guint i;

    if (reply == NULL)
        return g_strdup("No diff.\n");

    object = json_node_get_object(reply);
    g_string_append(text, clawt_ipc_payload_string(object, "diff") != NULL
                              ? clawt_ipc_payload_string(object, "diff") : "");
    untracked = json_object_has_member(object, "untracked")
        ? json_object_get_array_member(object, "untracked") : NULL;

    for (i = 0; untracked != NULL && i < json_array_get_length(untracked); i++)
        g_string_append_printf(text, "new, not yet added: %s\n",
                               json_array_get_string_element(untracked, i));

    if (text->len == 0)
        g_string_append(text, "No changes yet.\n");

    if (json_object_get_boolean_member_with_default(object, "truncated",
                                                    FALSE))
        g_string_append(text,
                        "\n(cut short: read the rest in the checkout)\n");

    return g_string_free(g_steal_pointer(&text), FALSE);
}

static void
on_best_of_second(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                  gpointer user_data)
{
    BestOfPair *pair = user_data;
    g_autofree gchar *second = best_of_diff_body(reply);
    g_autofree gchar *both = NULL;

    (void)error;

    both = g_strdup_printf("----- left -----\n%s\n----- %s -----\n%s",
                           pair->first_text != NULL ? pair->first_text : "",
                           pair->other_id != NULL ? pair->other_id : "right",
                           second != NULL ? second : "");
    clawt_lrg_show_text(app, "best-of candidates",
                        "The two attempts, side by side.", both);
}

static void
on_best_of_first(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                 gpointer user_data)
{
    BestOfPair *pair = user_data;

    (void)error;

    pair->first_text = best_of_diff_body(reply);
    pair->handed_on = TRUE;
    clawt_lrg_request(app, "task.diff",
                      clawt_ipc_payload_new("task", pair->other_id, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_best_of_second, pair,
                      best_of_pair_free);
}

static void
on_best_of_compare(LrgButton *button, gpointer user_data)
{
    LrgWidget *left = g_object_get_data(G_OBJECT(button), "left");
    LrgWidget *right = g_object_get_data(G_OBJECT(button), "right");
    const gchar *left_id = clawt_lrg_combo_id(left);
    const gchar *right_id = clawt_lrg_combo_id(right);
    BestOfPair *pair;

    (void)user_data;

    if (left_id == NULL || right_id == NULL)
        return;

    pair = g_new0(BestOfPair, 1);
    pair->other_id = g_strdup(right_id);
    clawt_lrg_request(tasks.app, "task.diff",
                      clawt_ipc_payload_new("task", left_id, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_best_of_first, pair,
                      best_of_pair_free_unless_handed);
}

static void
on_best_of_pick(LrgButton *button, gpointer user_data)
{
    const gchar *group_id = g_object_get_data(G_OBJECT(button), "group-id");
    const gchar *pick = g_object_get_data(G_OBJECT(button), "pick");

    (void)user_data;

    clawt_lrg_request(tasks.app, "task.rank",
                      clawt_ipc_payload_new("task", group_id, "pick", pick,
                                            NULL),
                      CLAWT_LRG_REQUEST_NONE, on_task_done,
                      (gpointer)"Ranked", NULL);
}

static void
add_best_of_lrg(LrgWidget *content, JsonObject *root, JsonObject *task,
                const gchar *page_id)
{
    JsonObject *group;
    JsonArray *cands;
    g_autofree gchar *group_id = NULL;
    g_autofree gchar *blurb = NULL;
    g_autoptr(GPtrArray) ids = NULL;
    g_autoptr(GPtrArray) labels = NULL;
    const gchar *stored;
    guint c;

    if (root == NULL || !json_object_has_member(root, "group") ||
        task == NULL)
        return;

    group = json_object_get_object_member(root, "group");
    cands = json_object_has_member(group, "candidates")
        ? json_object_get_array_member(group, "candidates") : NULL;
    group_id = g_strdup(
        json_object_get_boolean_member_with_default(task, "best_of", FALSE)
            ? page_id
            : (clawt_ipc_payload_string(task, "group_id") != NULL
                   ? clawt_ipc_payload_string(task, "group_id") : page_id));
    stored = clawt_ipc_payload_string(group, "pick");
    blurb = g_strdup_printf(
        "%s. $%.2f across the attempts.%s%s",
        clawt_ipc_payload_string(group, "state") != NULL
            ? clawt_ipc_payload_string(group, "state") : "?",
        json_object_get_double_member_with_default(group, "spend_usd", 0),
        (stored != NULL && *stored != '\0') ? " Recommended " : "",
        (stored != NULL) ? stored : "");

    clawt_lrg_take(content, clawt_lrg_label("best-of candidates", "heading"));
    clawt_lrg_take(content, clawt_lrg_paragraph(blurb, "muted"));

    if (clawt_ipc_payload_string(group, "merge_suggestion") != NULL)
        clawt_lrg_take(content, clawt_lrg_paragraph(
            clawt_ipc_payload_string(group, "merge_suggestion"), NULL));

    ids = g_ptr_array_new();
    labels = g_ptr_array_new_with_free_func(g_free);

    for (c = 0; cands != NULL && c < json_array_get_length(cands); c++) {
        JsonObject *cand = json_array_get_object_element(cands, c);
        const gchar *cid = clawt_ipc_payload_string(cand, "id");
        LrgWidget *row;
        LrgWidget *choose;
        g_autofree gchar *line = NULL;

        if (cid == NULL)
            continue;

        line = g_strdup_printf(
            "#%" G_GINT64_FORMAT " %s · %s · %s · $%.2f",
            json_object_get_int_member_with_default(cand, "index", 0),
            clawt_ipc_payload_string(cand, "assignee") != NULL
                ? clawt_ipc_payload_string(cand, "assignee") : "?",
            clawt_ipc_payload_string(cand, "model") != NULL
                ? clawt_ipc_payload_string(cand, "model") : "",
            clawt_ipc_payload_string(cand, "state") != NULL
                ? clawt_ipc_payload_string(cand, "state") : "?",
            json_object_get_double_member_with_default(cand, "spend_usd", 0));
        row = clawt_lrg_row(cid, line);
        choose = task_button("Choose", page_id, G_CALLBACK(on_best_of_pick));
        g_object_set_data_full(G_OBJECT(choose), "pick", g_strdup(cid),
                               g_free);
        g_object_set_data_full(G_OBJECT(choose), "group-id",
                               g_strdup(group_id), g_free);
        clawt_lrg_row_add_suffix(row, choose);
        clawt_lrg_take(content, row);

        if (clawt_ipc_payload_string(cand, "diffstat") != NULL)
            clawt_lrg_take(content, clawt_lrg_paragraph(
                clawt_ipc_payload_string(cand, "diffstat"), "caption"));

        g_ptr_array_add(ids, (gpointer)cid);
        g_ptr_array_add(labels, g_strdup(line));
    }

    g_ptr_array_add(ids, NULL);
    g_ptr_array_add(labels, NULL);

    if (ids->len > 2) {
        LrgWidget *line = clawt_lrg_hbox(8.0f);
        LrgWidget *left = clawt_lrg_combo(
            (const gchar *const *)ids->pdata,
            (const gchar *const *)labels->pdata, NULL);
        const gchar *second = (cands != NULL &&
                               json_array_get_length(cands) > 1)
            ? clawt_ipc_payload_string(
                  json_array_get_object_element(cands, 1), "id")
            : NULL;
        LrgWidget *right = clawt_lrg_combo(
            (const gchar *const *)ids->pdata,
            (const gchar *const *)labels->pdata, second);
        LrgWidget *compare = task_button("Compare", page_id,
                                         G_CALLBACK(on_best_of_compare));

        g_object_set_data(G_OBJECT(compare), "left", left);
        g_object_set_data(G_OBJECT(compare), "right", right);
        clawt_lrg_take(line, left);
        clawt_lrg_take(line, right);
        clawt_lrg_take(line, compare);
        clawt_lrg_take(content, line);
    }

    {
        LrgWidget *picks = clawt_lrg_hbox(8.0f);

        if (stored != NULL && *stored != '\0') {
            LrgWidget *accept = task_button("Accept the pick", page_id,
                                            G_CALLBACK(on_best_of_pick));

            g_object_set_data_full(G_OBJECT(accept), "pick",
                                   g_strdup("accept"), g_free);
            g_object_set_data_full(G_OBJECT(accept), "group-id",
                                   g_strdup(group_id), g_free);
            clawt_lrg_take(picks, accept);
        }

        {
            LrgWidget *reject = task_button("Reject all", page_id,
                                            G_CALLBACK(on_best_of_pick));

            g_object_set_data_full(G_OBJECT(reject), "pick",
                                   g_strdup("reject"), g_free);
            g_object_set_data_full(G_OBJECT(reject), "group-id",
                                   g_strdup(group_id), g_free);
            clawt_lrg_take(picks, reject);
        }

        clawt_lrg_take(content, picks);
    }
}

/*
 * Everything known about one task -- what was asked, its thread, its
 * history -- and a box to comment in, the dialog's primary action.
 */
static void
on_task_shown(ClawtLrgApp *app, JsonNode *reply, const GError *error,
              gpointer user_data)
{
    JsonObject *root = clawt_ipc_reply_object(reply);
    JsonObject *task = (root != NULL && json_object_has_member(root, "task"))
        ? json_object_get_object_member(root, "task") : NULL;
    TaskForm *form;
    LrgWidget *content;
    JsonArray *rows;
    g_autofree gchar *who = NULL;
    guint i;

    if (task == NULL)
        return;

    form = g_new0(TaskForm, 1);
    form->task_id = g_strdup(user_data);
    content = clawt_lrg_vbox(10.0f);
    who = clawt_lrg_task_title(task);

    clawt_lrg_take(content, clawt_lrg_badge(
        clawt_ipc_payload_string(task, "state"),
        clawt_lrg_task_tone(clawt_ipc_payload_string(task, "state"))));
    clawt_lrg_take(content, clawt_lrg_paragraph(who, "muted"));
    clawt_lrg_take(content, clawt_lrg_paragraph(
        clawt_ipc_payload_string(task, "prompt"), NULL));

    if (clawt_ipc_payload_string(task, "result") != NULL)
        clawt_lrg_take(content, dated_line(
            "Result", clawt_ipc_payload_int(task, "finished_at", 0),
            clawt_ipc_payload_string(task, "result")));

    add_best_of_lrg(content, root, task, form->task_id);

    clawt_lrg_take(content, clawt_lrg_label("Thread", "heading"));
    rows = json_object_has_member(root, "notes")
        ? json_object_get_array_member(root, "notes") : NULL;

    for (i = 0; rows != NULL && i < json_array_get_length(rows); i++) {
        JsonObject *note = json_array_get_object_element(rows, i);
        g_autofree gchar *title = g_strdup_printf(
            "%s (%s)",
            clawt_ipc_payload_string(note, "author") != NULL
                ? clawt_ipc_payload_string(note, "author") : "clawtilla",
            clawt_ipc_payload_string(note, "kind"));

        clawt_lrg_take(content, dated_line(
            title, clawt_ipc_payload_int(note, "at", 0),
            clawt_ipc_payload_string(note, "body")));
    }

    if (rows == NULL || json_array_get_length(rows) == 0)
        clawt_lrg_take(content, clawt_lrg_paragraph(
            "Nothing said about it yet.", "muted"));

    /*
     * What it waits for, each with Stop waiting, and for a backlog or
     * held task an id to add.
     */
    {
        JsonArray *after = json_object_has_member(task, "after")
            ? json_object_get_array_member(task, "after") : NULL;
        const gchar *state = clawt_ipc_payload_string(task, "state");
        guint w;

        clawt_lrg_take(content, clawt_lrg_label("Waits for", "heading"));

        for (w = 0; after != NULL && w < json_array_get_length(after); w++) {
            const gchar *blocker = json_array_get_string_element(after, w);
            LrgWidget *row = clawt_lrg_row(blocker, NULL);
            LrgWidget *stop = task_button("Stop waiting", form->task_id,
                                          G_CALLBACK(on_unlink_clicked));

            g_object_set_data_full(G_OBJECT(stop), "blocker",
                                   g_strdup(blocker), g_free);
            clawt_lrg_row_add_suffix(row, stop);
            clawt_lrg_take(content, row);
        }

        if (g_strcmp0(state, "unassigned") == 0 ||
            g_strcmp0(state, "blocked") == 0) {
            LrgWidget *line = clawt_lrg_hbox(8.0f);
            LrgWidget *entry = clawt_lrg_entry(NULL, "task id");
            LrgWidget *add = task_button("Wait for it", form->task_id,
                                         G_CALLBACK(on_link_clicked));

            g_object_set_data(G_OBJECT(add), "entry", entry);
            clawt_lrg_take(line, entry);
            clawt_lrg_take(line, add);
            clawt_lrg_take(content, line);
        } else if (after == NULL) {
            clawt_lrg_take(content, clawt_lrg_paragraph(
                "Nothing. Only a task on the backlog can be made to wait.",
                "muted"));
        }
    }

    form->comment = clawt_lrg_editor("", NULL);
    clawt_lrg_take(content, clawt_lrg_label("Comment", "heading"));
    clawt_lrg_take(content, clawt_lrg_paragraph(
        "Kept on the task. While it is with its assignee they hear it too, "
        "in the conversation the work is in.", "muted"));
    clawt_lrg_take(content, form->comment);

    /*
     * Its checkout: where, on which branch, and what changed -- the diff
     * works after removal too, from the branch the repository kept.
     */
    if (json_object_has_member(task, "checkout")) {
        JsonObject *checkout = json_object_get_object_member(task, "checkout");
        gboolean present = json_object_get_boolean_member_with_default(
            checkout, "present", FALSE);
        g_autofree gchar *where = g_strdup_printf(
            "Branch %s of %s, from %.12s. %s",
            clawt_ipc_payload_string(checkout, "branch"),
            clawt_ipc_payload_string(checkout, "repo"),
            clawt_ipc_payload_string(checkout, "base") != NULL
                ? clawt_ipc_payload_string(checkout, "base") : "",
            present ? clawt_ipc_payload_string(checkout, "path")
                    : "The checkout was removed; the branch is kept.");
        LrgWidget *line = clawt_lrg_hbox(8.0f);

        clawt_lrg_take(content, clawt_lrg_label("Changes", "heading"));
        clawt_lrg_take(content, clawt_lrg_paragraph(where, "muted"));
        clawt_lrg_take(line, task_button("Show changes", form->task_id,
                                         G_CALLBACK(on_changes_clicked)));
        if (present)
            clawt_lrg_take(line, task_button(
                "Remove checkout", form->task_id,
                G_CALLBACK(on_remove_checkout_clicked)));
        clawt_lrg_take(content, line);
    }

    /*
     * Its VENTURE ticket (0.44.0): the link when it is kept current, or
     * why it is not -- and Retry when the mirror skipped it or gave up.
     */
    if (root != NULL && json_object_has_member(root, "venture")) {
        JsonObject *venture = json_object_get_object_member(root, "venture");
        const gchar *vstate = clawt_ipc_payload_string(venture, "state");
        const gchar *reason = clawt_ipc_payload_string(venture, "reason");
        const gchar *url = clawt_ipc_payload_string(venture, "url");
        LrgWidget *line = clawt_lrg_hbox(8.0f);
        g_autofree gchar *said = NULL;

        if (g_strcmp0(vstate, "synced") == 0)
            said = g_strdup_printf("Ticket #%" G_GINT64_FORMAT
                                   ", kept current as the task moves.",
                                   json_object_get_int_member_with_default(
                                       venture, "ticket", 0));
        else if (g_strcmp0(vstate, "queued") == 0)
            said = g_strdup_printf("Waiting to be sent%s%s",
                                   reason != NULL ? ": " : ".",
                                   reason != NULL ? reason : "");
        else if (g_strcmp0(vstate, "skipped") == 0)
            said = g_strdup_printf("Not mirrored: %s",
                                   reason != NULL ? reason : "no reason given");
        else
            said = g_strdup_printf("The mirror gave up: %s",
                                   reason != NULL ? reason : "no reason given");

        clawt_lrg_take(content, clawt_lrg_label("VENTURE", "heading"));
        clawt_lrg_take(content, clawt_lrg_paragraph(said, "muted"));

        if (url != NULL) {
            LrgWidget *open = task_button("Open in VENTURE", form->task_id,
                                          G_CALLBACK(on_venture_open_clicked));

            g_object_set_data_full(G_OBJECT(open), "url", g_strdup(url),
                                   g_free);
            clawt_lrg_take(line, open);
        }

        if (g_strcmp0(vstate, "dead") == 0 ||
            g_strcmp0(vstate, "skipped") == 0)
            clawt_lrg_take(line, task_button(
                "Retry", form->task_id,
                G_CALLBACK(on_venture_retry_clicked)));

        clawt_lrg_take(content, line);
    }

    /* Who reviews it, and the operator's two answers while it waits. */
    if (clawt_ipc_payload_string(task, "reviewer") != NULL) {
        g_autofree gchar *reviewed = g_strdup_printf(
            "Reviewed by %s",
            g_strcmp0(clawt_ipc_payload_string(task, "reviewer"), "user") == 0
                ? "you" : clawt_ipc_payload_string(task, "reviewer"));

        clawt_lrg_take(content, clawt_lrg_label("Review", "heading"));
        clawt_lrg_take(content, clawt_lrg_paragraph(reviewed, "muted"));

        if (g_strcmp0(clawt_ipc_payload_string(task, "state"), "review") == 0) {
            LrgWidget *line = clawt_lrg_hbox(8.0f);
            LrgWidget *accept = task_button("Accept", form->task_id,
                                            G_CALLBACK(on_review_clicked));
            LrgWidget *changes = task_button(
                "Request changes (from the comment box)", form->task_id,
                G_CALLBACK(on_review_clicked));

            g_object_set_data(G_OBJECT(accept), "verdict", (gpointer)"accept");
            g_object_set_data(G_OBJECT(changes), "verdict",
                              (gpointer)"changes");
            g_object_set_data(G_OBJECT(changes), "editor", form->comment);
            clawt_lrg_take(line, accept);
            clawt_lrg_take(line, changes);
            clawt_lrg_take(content, line);
        }
    }

    /*
     * What it would do again, run against copies: a past task replayed
     * from tasks.db, never from a mailbox item that may be pruned.
     */
    {
        LrgWidget *line = clawt_lrg_hbox(8.0f);

        clawt_lrg_take(content, clawt_lrg_label("Rehearse", "heading"));
        clawt_lrg_take(content, clawt_lrg_paragraph(
            "Runs it again on a throwaway copy of its assignee. Reads are "
            "real; anything that would leave the fleet is recorded and "
            "never sent. The report is in Rehearsals.", "muted"));
        clawt_lrg_take(line, task_button("Rehearse", form->task_id,
                                         G_CALLBACK(on_rehearse_clicked)));
        clawt_lrg_take(content, line);
    }

    clawt_lrg_take(content, clawt_lrg_label("History", "heading"));
    rows = json_object_has_member(root, "journal")
        ? json_object_get_array_member(root, "journal") : NULL;

    for (i = 0; rows != NULL && i < json_array_get_length(rows); i++) {
        JsonObject *entry = json_array_get_object_element(rows, i);

        clawt_lrg_take(content, dated_line(
            clawt_ipc_payload_string(entry, "state"),
            clawt_ipc_payload_int(entry, "at", 0),
            clawt_ipc_payload_string(entry, "what")));
    }

    /*
     * In a scroller: a task's thread and history are as long as the work
     * was, and a dialog taller than the window cannot be read or closed.
     */
    {
        LrgScrollBox *scroll = lrg_scroll_box_new();

        lrg_scroll_box_set_hscroll(scroll, FALSE);
        lrg_scroll_box_set_vscroll(scroll, TRUE);
        lrg_scroll_box_set_kinetic(scroll, TRUE);
        lrg_scroll_box_set_child(scroll, content);
        g_object_unref(content);
        lrg_widget_set_min_size(LRG_WIDGET(scroll),
                                560.0f * (gfloat)app->scale,
                                520.0f * (gfloat)app->scale);

        g_object_unref(clawt_lrg_dialog(
            app, clawt_ipc_payload_string(task, "title") != NULL
                     ? clawt_ipc_payload_string(task, "title")
                     : form->task_id,
            NULL, LRG_WIDGET(scroll), "Comment", FALSE, on_comment_response,
            form, task_form_free));
        g_object_unref(scroll);
    }
}

void
clawt_lrg_tasks_show(ClawtLrgApp *app, const gchar *task_id)
{
    if (app == NULL || task_id == NULL || *task_id == '\0')
        return;

    tasks.app = app;
    clawt_lrg_request(app, "task.show",
                      clawt_ipc_payload_new("task", task_id, "journal", "true",
                                            NULL),
                      CLAWT_LRG_REQUEST_NONE, on_task_shown,
                      g_strdup(task_id), g_free);
}

static void
on_details_clicked(LrgButton *button, gpointer user_data)
{
    const gchar *id = g_object_get_data(G_OBJECT(button), "task-id");

    (void)user_data;

    if (id == NULL)
        return;

    clawt_lrg_tasks_show(tasks.app, id);
}

/* A card button carrying its task's id. */
static LrgWidget *
task_button(const gchar *label, const gchar *task_id, GCallback callback)
{
    LrgWidget *button = clawt_lrg_button(label, "flat", callback, NULL);

    g_object_set_data_full(G_OBJECT(button), "task-id", g_strdup(task_id),
                           g_free);
    return button;
}

static LrgWidget *
task_card(JsonObject *task, guint depth)
{
    const gchar *state = clawt_ipc_payload_string(task, "state");
    const gchar *prompt = clawt_ipc_payload_string(task, "prompt");
    const gchar *reason = clawt_ipc_payload_string(task, "reason");
    const gchar *note = clawt_lrg_task_note(task);
    g_autofree gchar *title = clawt_lrg_task_title(task);
    LrgWidget *body = clawt_lrg_vbox(6.0f);
    /* the task's title, with who it is between underneath */
    LrgWidget *row = clawt_lrg_row(
        clawt_ipc_payload_string(task, "title") != NULL
            ? clawt_ipc_payload_string(task, "title") : title,
        title);
    LrgWidget *card;
    LrgInsets indent = { TASK_INDENT * (gfloat)depth, 0.0f, 0.0f, 0.0f };
    g_autofree gchar *note_room = NULL;

    if (depth > 0)
        clawt_lrg_row_add_prefix(row, clawt_lrg_label("\342\206\263",
                                                      "muted"));

    /*
     * Coloured by the library's rule, the one the web client uses: the
     * GTK badges were one grey whatever the state, so a failed task and
     * a pending one looked alike.
     */
    clawt_lrg_row_add_suffix(row, clawt_lrg_badge(
                                      (state != NULL) ? state : "?",
                                      clawt_lrg_task_tone(state)));

    /* A consultation: its result is an answer, not work done. */
    if (clawt_ipc_payload_boolean(task, "consult", FALSE))
        clawt_lrg_row_add_suffix(row, clawt_lrg_badge(
                                          clawt_task_consult_label(), "info"));

    /* The room the work runs in, and the way into it. */
    {
        const gchar *room = clawt_ipc_payload_string(task, "thread_room");
        g_autofree gchar *summary = clawt_task_thread_summary(room);

        if (summary != NULL) {
            LrgWidget *open = clawt_lrg_button("Open room", "flat",
                                               G_CALLBACK(on_open_room_clicked),
                                               NULL);

            g_object_set_data_full(G_OBJECT(open), "room-id",
                                   g_strdup(room), g_free);
            clawt_lrg_row_add_suffix(row, open);
            note_room = g_steal_pointer(&summary);
        }
    }

    /* Off the backlog: pick who does it. */
    if (g_strcmp0(state, "unassigned") == 0)
        clawt_lrg_row_add_suffix(row, task_button(
            "Assign\342\200\246", clawt_ipc_payload_string(task, "id"),
            G_CALLBACK(on_assign_clicked)));

    /* Its thread, history and a box to comment in. */
    clawt_lrg_row_add_suffix(row, task_button(
        "Details", clawt_ipc_payload_string(task, "id"),
        G_CALLBACK(on_details_clicked)));

    if (clawt_lrg_task_cancellable(state)) {
        LrgWidget *cancel = clawt_lrg_button("Cancel", "flat",
                                             G_CALLBACK(on_cancel_clicked),
                                             NULL);

        g_object_set_data_full(
            G_OBJECT(cancel), "task-id",
            g_strdup(clawt_ipc_payload_string(task, "id")), g_free);
        clawt_lrg_row_add_suffix(row, cancel);
    }

    /*
     * Retry where the daemon would accept it -- the library's rule, so
     * the button and the refusal cannot disagree.
     */
    {
        gint value = 0;

        if (clawt_enum_from_nick(CLAWT_TYPE_TASK_STATE, state, &value) &&
            clawt_task_state_is_retryable((ClawtTaskState)value))
            clawt_lrg_row_add_suffix(
                row, retry_button("task",
                                  clawt_ipc_payload_string(task, "id")));
    }

    clawt_lrg_take(body, row);

    if (prompt != NULL && *prompt != '\0')
        clawt_lrg_take(body, clawt_lrg_paragraph(prompt, NULL));

    /*
     * The freshest thing anybody knows -- the assignee's own progress
     * note, or the caveat that nobody reported the work finished.  A
     * row that reads `completed` and nothing else cannot tell a reported
     * result from a turn that simply stopped.
     */
    /* The project it belongs to. */
    if (clawt_ipc_payload_string(task, "project") != NULL) {
        g_autofree gchar *chip = g_strdup_printf(
            "Project: %s", clawt_ipc_payload_string(task, "project"));

        clawt_lrg_take(body, clawt_lrg_paragraph(chip, "muted"));
    }

    /* A held task says what it is waiting for. */
    if (json_object_has_member(task, "waiting_on") &&
        json_array_get_length(json_object_get_array_member(task,
                                                           "waiting_on")) > 0) {
        g_autofree gchar *waits = clawt_task_waiting_caption(
            json_object_get_array_member(task, "waiting_on"));

        clawt_lrg_take(body, clawt_lrg_paragraph(waits, "caption"));
    }

    if (note != NULL)
        clawt_lrg_take(body, clawt_lrg_paragraph(note, "caption"));

    if (note_room != NULL)
        clawt_lrg_take(body, clawt_lrg_paragraph(note_room, "muted"));

    /* why it ended, which GTK carries as the badge's tooltip */
    if (reason != NULL && *reason != '\0')
        clawt_lrg_take(body, clawt_lrg_paragraph(reason, "muted"));

    card = clawt_lrg_card(body);
    lrg_widget_set_margin(card, &indent);

    if (g_strcmp0(state, "running") == 0)
        lrg_widget_add_class(card, "clawt-busy");

    return card;
}

static void
on_tasks(ClawtLrgApp *app, JsonNode *reply, const GError *error,
         gpointer user_data)
{
    g_autoptr(GPtrArray) rows = NULL;
    guint i;

    if (GPOINTER_TO_UINT(user_data) != tasks.seq || tasks.list == NULL)
        return;

    clawt_lrg_clear(tasks.list);

    /*
     * What the lists cover, in the library's words: the open tasks and
     * the last day's, kept across restarts -- or everything since the
     * daemon started, from one with no task store.
     */
    if (tasks.since != NULL) {
        JsonObject *root = clawt_ipc_reply_object(reply);
        g_autofree gchar *since = clawt_task_list_caption(
            clawt_ipc_payload_int(root, "since", 0),
            clawt_ipc_payload_boolean(root, "kept", FALSE),
            clawt_ipc_payload_int(root, "retention_days", 0),
            g_get_real_time() / G_USEC_PER_SEC);

        clawt_lrg_paragraph_set_text(tasks.since, since);
        lrg_widget_set_visible(tasks.since, reply != NULL);
    }

    if (reply == NULL) {
        clawt_lrg_take(tasks.list,
                       clawt_lrg_empty_state(
                           "Tasks are unavailable",
                           "Check the daemon connection, then reopen Tasks "
                           "to retry."));
        return;
    }

    rows = clawt_lrg_task_tree(reply);

    if (rows->len == 0) {
        clawt_lrg_take(tasks.list,
                       clawt_lrg_empty_state(
                           "No tasks yet",
                           "Ask an agent to delegate work. Its progress and "
                           "result will appear here."));
        return;
    }

    for (i = 0; i < rows->len; i++) {
        ClawtLrgTaskRow *row = g_ptr_array_index(rows, i);
        LrgWidget *card = task_card(row->task, row->depth);

        clawt_lrg_appear(app, card, i);
        clawt_lrg_take(tasks.list, card);
    }
}

static void
refresh_list(ClawtLrgApp *app, ClawtLrgRequestFlags flags)
{
    if (tasks.list == NULL)
        return;

    tasks.seq++;
    clawt_lrg_request(app, "task.list", NULL, flags, on_tasks,
                      GUINT_TO_POINTER(tasks.seq), NULL);
}

static LrgWidget *
build(ClawtLrgApp *app)
{
    LrgWidget *page = clawt_lrg_page_new(
        "Tasks", "What has been delegated, to whom, and whether it is still "
                 "going");
    LrgWidget *host;

    tasks.app = app;
    tasks.incidents_enabled = NULL;
    tasks.incidents_to = NULL;
    host = clawt_lrg_board_install(app, clawt_lrg_page_body(page));
    tasks.since = clawt_lrg_paragraph("", "muted");
    lrg_widget_set_visible(tasks.since, FALSE);
    clawt_lrg_add(host, tasks.since);
    g_object_unref(tasks.since);
    tasks.incidents = clawt_lrg_vbox(8.0f);
    clawt_lrg_add(host, tasks.incidents);
    g_object_unref(tasks.incidents);
    /* The way to write a task down, above the list. */
    {
        LrgWidget *add = clawt_lrg_button("New task", "primary",
                                          G_CALLBACK(on_new_task_clicked),
                                          NULL);

        clawt_lrg_take(host, add);
    }

    tasks.list = clawt_lrg_vbox(8.0f);
    clawt_lrg_add(host, tasks.list);
    g_object_unref(tasks.list);

    return page;
}

static void
refresh(ClawtLrgApp *app)
{
    refresh_incidents(app, CLAWT_LRG_REQUEST_NONE);
    refresh_list(app, CLAWT_LRG_REQUEST_NONE);
}

static void
event(ClawtLrgApp *app, ClawtEvent *ev)
{
    const gchar *kind = clawt_event_get_kind(ev);

    if (kind == NULL || app->page != CLAWT_PAGE_TASKS)
        return;

    clawt_lrg_board_on_event(app, ev);

    /*
     * Filing an incident changes no task, so it has its own prefix:
     * without it a report reached the lead and this page went on saying
     * nothing had broken.
     */
    if (g_str_has_prefix(kind, "task."))
        refresh_list(app, CLAWT_LRG_QUIET);

    if (g_str_has_prefix(kind, "task.") || g_str_has_prefix(kind, "incident."))
        refresh_incidents(app, CLAWT_LRG_QUIET);
}

static const ClawtLrgPage page_impl = {
    CLAWT_PAGE_TASKS, build, refresh, event
};

const ClawtLrgPage *
clawt_lrg_tasks_page(void)
{
    return &page_impl;
}
