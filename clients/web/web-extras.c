/*
 * web-extras.c - Files, memories, ordering, attachments and integrations
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The pieces of the GTK client that did not fall naturally into one of
 * the seven views: the agent's own org files, its memory store, dragging
 * the sidebar into an order, attaching a file to a message, and the
 * integration editor with its Matrix login.
 *
 * They are here rather than spread across the view modules because they
 * were built together, to close the gaps tools/clawt-client-parity.sh
 * found -- and keeping them in one place makes it obvious what that check
 * is for.
 */

#include "web-pages.h"

#include <string.h>

/* ── The agent's own files ───────────────────────────────────────── */

void
clawt_web_add_files_card(ClawtWebApp *app, HtmxElement *parent,
                         const gchar *agent_id)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    JsonObject *root;
    JsonArray *files;
    g_autoptr(HtmxDiv) card = NULL;
    HtmxElement *body;
    guint i;

    clawt_web_payload_set(payload, "agent", agent_id);
    reply = clawt_web_app_call(app, "agent.files",
                               clawt_web_payload_take(g_steal_pointer(&payload)));
    root = clawt_web_root(reply);
    files = clawt_web_member_array(root, "files");

    card = clawt_web_card("Workspace files",
                          clawt_web_member(root, "workspace", NULL));
    body = clawt_web_card_body(card);

    if (files == NULL || json_array_get_length(files) == 0) {
        clawt_web_add(body, clawt_web_empty(
            "No files yet",
            "They are scaffolded when the agent first starts."));
    }

    for (i = 0; files != NULL && i < json_array_get_length(files); i++) {
        JsonObject *file = json_array_get_object_element(files, i);
        const gchar *name = clawt_web_member(file, "name", "?");
        g_autoptr(HtmxDiv) row = htmx_div_new();
        g_autoptr(HtmxDiv) head = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(row), "list-item");
        htmx_element_add_class(HTMX_ELEMENT(head), "list-item-head");

        {
            g_autoptr(HtmxSpan) label = htmx_span_new();

            htmx_element_add_class(HTMX_ELEMENT(label), "list-item-title");
            htmx_node_set_text_content(HTMX_NODE(label), name);
            htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(label));
        }

        if (clawt_web_member_bool(file, "identity", FALSE))
            clawt_web_add(head, clawt_web_badge("identity", "info"));

        /*
         * A generated file has a region clawtilla owns and nothing else.
         * Saying so is what stops somebody editing the managed half and
         * wondering why it comes back.
         */
        if (clawt_web_member_bool(file, "generated", FALSE))
            clawt_web_add(head, clawt_web_badge("managed region", "warn"));

        if (!clawt_web_member_bool(file, "exists", TRUE))
            clawt_web_add(head, clawt_web_badge("missing", "bad"));

        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(head));

        clawt_web_add(row, clawt_web_text(
            clawt_web_member(file, "title", ""), "list-item-sub"));
        clawt_web_add(row, clawt_web_text(
            clawt_web_member(file, "path", ""), "small muted mono"));

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
    }

    htmx_node_add_child(HTMX_NODE(parent), HTMX_NODE(card));
}

/* ── The memory store ────────────────────────────────────────────── */

void
clawt_web_add_memory_card(ClawtWebApp *app, HtmxElement *parent,
                          const gchar *agent_id, const gchar *query)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *memories;
    g_autoptr(HtmxDiv) card = clawt_web_card(
        "Memories",
        "The searchable per-agent store. Not the same thing as the "
        "MEMORY.md budget above -- that one is libreclaw's, and is only "
        "a size limit.");
    HtmxElement *body = clawt_web_card_body(card);
    g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL, FALSE);
    g_autofree gchar *action = g_strdup_printf("/a/%s/memories", escaped);
    g_autoptr(HtmxForm) form = clawt_web_form(action);
    guint i;

    clawt_web_payload_set(payload, "agent", agent_id);

    if (query != NULL && *query != '\0')
        clawt_web_payload_set(payload, "query", query);

    /*
     * A query typed by a person goes straight into FTS5's parser, where
     * a stray quote or a bare NOT is a syntax error rather than a search
     * -- and a failed search reports no matches, not an error, so it
     * looks exactly like an empty store. The daemon quotes it as a
     * phrase; this only has to say so when nothing comes back.
     */
    reply = clawt_web_app_call(
        app, (query != NULL && *query != '\0') ? "memory.search"
                                               : "memory.list",
        clawt_web_payload_take(g_steal_pointer(&payload)));

    clawt_web_add(form, clawt_web_field("Search", "q", query,
                                        "what to look for"));

    {
        g_autoptr(HtmxDiv) row = htmx_div_new();
        g_autoptr(HtmxButton) go = clawt_web_button("Search", "default");

        htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
        htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(go));
        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
    }

    htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));

    memories = clawt_web_member_array(clawt_web_root(reply), "memories");

    if (reply == NULL) {
        clawt_web_add(body, clawt_web_notice(
            clawt_web_app_last_error(app), "bad"));
    } else if (memories == NULL || json_array_get_length(memories) == 0) {
        clawt_web_add(body, clawt_web_empty(
            (query != NULL && *query != '\0') ? "Nothing matched"
                                              : "Nothing remembered yet",
            "An agent writes here through its own tools. Memories are off "
            "unless memories.enabled is set."));
    }

    for (i = 0; memories != NULL && i < json_array_get_length(memories); i++) {
        JsonObject *memory = json_array_get_object_element(memories, i);
        g_autoptr(HtmxDiv) row = htmx_div_new();
        g_autoptr(HtmxDiv) head = htmx_div_new();
        g_autofree gchar *when = clawt_web_relative_time(
            clawt_web_member_int(memory, "created_at", 0));
        g_autofree gchar *title = NULL;

        htmx_element_add_class(HTMX_ELEMENT(row), "list-item");
        htmx_element_add_class(HTMX_ELEMENT(head), "list-item-head");

        /*
         * The daemon sends `content` and `summary` (daemon-memory.c).  This
         * read `title` and `body`, which it has never sent, so every row
         * drew its id over an empty line.  The title rule is the library's,
         * shared with the other clients.
         */
        title = clawt_memory_title(clawt_web_member(memory, "summary", NULL),
                                   clawt_web_member(memory, "content", NULL),
                                   120);

        {
            g_autoptr(HtmxSpan) label = htmx_span_new();

            htmx_element_add_class(HTMX_ELEMENT(label), "list-item-title");
            htmx_node_set_text_content(
                HTMX_NODE(label),
                (*title != '\0') ? title
                                  : clawt_web_member(memory, "id", "?"));
            htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(label));
        }

        if (clawt_web_member(memory, "category", NULL) != NULL)
            clawt_web_add(head, clawt_web_badge(
                clawt_web_member(memory, "category", ""), "info"));

        if (clawt_web_member_bool(memory, "pinned", FALSE))
            clawt_web_add(head, clawt_web_badge("pinned", "warn"));

        if (*when != '\0') {
            g_autoptr(HtmxSpan) stamp = htmx_span_new();

            htmx_element_add_class(HTMX_ELEMENT(stamp), "muted small");
            htmx_node_set_text_content(HTMX_NODE(stamp), when);
            htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(stamp));
        }

        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(head));
        /* the whole content, unless the title already is all of it */
        if (g_strcmp0(title, clawt_web_member(memory, "content", "")) != 0)
            clawt_web_add(row, clawt_web_text(
                clawt_web_member(memory, "content", ""), "list-item-sub"));
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
    }

    htmx_node_add_child(HTMX_NODE(parent), HTMX_NODE(card));
}

/* ── Ordering the fleet ──────────────────────────────────────────── */

/*
 * Move one agent up or down, by sending the whole list.
 *
 * The daemon numbers from what it is given, so one frame describes the
 * arrangement completely -- a stale client cannot produce a
 * half-applied reorder, and an id the daemon no longer has is skipped
 * rather than refused.
 *
 * Up and down buttons rather than dragging, because dragging needs
 * JavaScript to be worth anything and this page works without it. The
 * order itself lives in clawtilla.yaml either way, so an agent moved to
 * the top here is at the top in the GTK client too.
 */
static HtmxResponse *
on_reorder(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    gint index = -1;
    g_autoptr(GPtrArray) entries = clawt_web_sidebar_entries(app, agent_id,
                                                             &index);
    const gchar *message = NULL;

    /*
     * The whole sidebar, not only the agents.
     *
     * What this sends is a renumbering: a frame carrying only the
     * agents would number them from ten while the rooms kept whatever
     * they had, and the two scales would interleave in a way nobody
     * asked for.  Both move buttons therefore build one list, through
     * one helper, so an agent moved and a room moved cannot disagree
     * about what the list is.
     */
    if (index < 0)
        return clawt_web_after_action(app, request, agent_id,
                                      CLAWT_PAGE_CHAT, NULL);

    if (!clawt_web_move_entry(app, entries, index,
                              htmx_request_get_query_param(request,
                                                           "direction"),
                              &message))
        return clawt_web_error_page(app, request, agent_id,
                                    CLAWT_PAGE_CHAT,
                                    clawt_web_app_last_error(app));

    return clawt_web_after_action(app, request, agent_id, CLAWT_PAGE_CHAT,
                                  message);
}

/*
 * Move one agent onto a team from the sidebar.
 *
 * The counterpart of the GTK client's drag onto a team heading.  Not a
 * drag here for the same reason the ordering is buttons: dragging needs
 * JavaScript to be worth anything, and this page works without it.  The
 * result is identical either way -- both write `agents.team`, so an
 * agent moved here has moved in the GTK client too.
 *
 * Registered from web-extras rather than beside the views, because
 * `/a/:id/:view` matches everything under an agent and answers 200 with
 * the chat page for anything it swallows.
 */
static HtmxResponse *
on_set_team(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *team = clawt_web_form_value(request, "team");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *said = NULL;

    /*
     * An absent field is a list nobody touched; an empty one is somebody
     * choosing "No team", which is a value rather than a refusal to
     * answer.
     */
    if (team == NULL)
        return clawt_web_after_action(app, request, agent_id,
                                      CLAWT_PAGE_CHAT, "Nothing changed.");

    clawt_web_payload_set(payload, "agent", agent_id);
    clawt_web_payload_set(payload, "key", "team");
    clawt_web_payload_set(payload, "value", team);

    reply = clawt_web_app_call(app, "agent.set",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL) {
        /* Copied here: rendering the page below frees it and writes another. */
        g_autofree gchar *why = g_strdup(clawt_web_app_last_error(app));

        return clawt_web_error_page(app, request, agent_id,
                                    CLAWT_PAGE_CHAT, why);
    }

    /*
     * Named the way the sidebar names it.  The form carries the id
     * because that is what `agents.team` holds, but "moved to research"
     * and a heading reading "Research" are two names for one thing, and
     * a person reading the toast has no way to know that.
     */
    if (*team != '\0') {
        g_autoptr(JsonNode) teams = clawt_web_app_call(app, "team.list", NULL);
        JsonArray *list = clawt_web_member_array(clawt_web_root(teams),
                                                 "teams");
        guint i;
        const gchar *name = team;

        for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
            JsonObject *one = json_array_get_object_element(list, i);

            if (g_strcmp0(clawt_web_member(one, "id", ""), team) == 0) {
                name = clawt_web_member(one, "name", team);
                break;
            }
        }

        said = g_strdup_printf("%s moved to %s.", agent_id, name);
    } else {
        said = g_strdup_printf("%s taken off its team.", agent_id);
    }

    return clawt_web_after_action(app, request, agent_id,
                                  CLAWT_PAGE_CHAT, said);
}

/* ── Attachments ─────────────────────────────────────────────────── */

/*
 * Files are sent with a message now, through the composer's own post
 * (on_send in web-chat.c); the separate /attach route that wrote a file
 * and told the agent nothing is gone.  Removing one from the agent's
 * exchange is still its own act.
 */
static HtmxResponse *
on_attach_remove(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *name = htmx_request_get_query_param(request, "name");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;

    clawt_web_payload_set(payload, "agent", agent_id);
    clawt_web_payload_set(payload, "name", name);

    reply = clawt_web_app_call(app, "attachment.remove",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        return clawt_web_error_page(app, request, agent_id,
                                    CLAWT_PAGE_CHAT,
                                    clawt_web_app_last_error(app));

    return clawt_web_after_action(app, request, agent_id,
                                  CLAWT_PAGE_CHAT, "Attachment removed.");
}

/* ── The integration editor ──────────────────────────────────────── */

/*
 * The value a `when_key` currently holds, resolved.
 *
 * An instance that has never had one written is on the field's default,
 * and passing NULL through would hide every conditional field of the
 * backend it is actually using -- so the resolution happens here rather
 * than being left to whatever each caller remembers.
 */
static const gchar *
field_when_value(const gchar *type, const gchar *when_key,
                 JsonObject *values)
{
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;

    if (when_key == NULL)
        return NULL;

    for (i = 0, list = clawt_integration_fields(type, &n); i < n; i++) {
        const gchar *current;

        if (g_strcmp0(list[i].key, when_key) != 0)
            continue;

        current = clawt_web_member(values, when_key, NULL);

        if (current != NULL && *current != '\0')
            return current;

        return clawt_integration_field_default(&list[i]);
    }

    return clawt_web_member(values, when_key, NULL);
}

/*
 * The form for one integration type.
 *
 * This used to walk the schema for `agents.integrations.<type>.*` and
 * label every input with the raw key -- `imap_host`, `smtp_port`,
 * `access_token` -- using the schema's whole documentation paragraph as
 * the placeholder.  For `mcp`, `notify` and `connector` that prefix does
 * not exist at all, so all three rendered "This type declares no
 * settings of its own" and could not be configured from this client
 * however long you looked at them.
 *
 * It walks clawt_integration_fields() now, which is the same table the
 * GTK client draws from -- so the two cannot come to call a field two
 * different things, and a type added to it appears in both.
 */
static void
add_integration_fields(HtmxElement *form, const gchar *type,
                       JsonObject *values)
{
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;

    list = clawt_integration_fields(type, &n);

    if (n == 0) {
        clawt_web_add(form, clawt_web_text(
            "This one needs no settings of its own.", "small muted"));
        return;
    }

    for (i = 0; i < n; i++) {
        const ClawtIntegrationField *field = &list[i];
        const gchar *when = field_when_value(type, field->when_key, values);
        const gchar *value = clawt_web_member(values, field->key, NULL);

        /*
         * A field that does not apply to what has been chosen is left
         * out rather than disabled.  One that is present and irrelevant
         * reads as something you have failed to fill in -- which is what
         * made a desktop notification ask for a Matrix homeserver.
         */
        if (!clawt_integration_field_applies(field, when))
            continue;

        switch (field->kind) {
        case CLAWT_FIELD_BOOLEAN:
            /* An unset flag is drawn at the schema's default. */
            clawt_web_add(form, clawt_web_switch_field(
                field->label, field->key, field->hint,
                (values != NULL && json_object_has_member(values, field->key))
                    ? clawt_web_schema_flag(values, field->key)
                    : clawt_integration_field_flag_default(field)));
            break;

        case CLAWT_FIELD_SECRET:
            /*
             * Never the value.  The daemon writes a secret by naming its
             * reference and there is no path that could put one in the
             * file, so a form showing the current value would be showing
             * a reference at best and inviting a live token at worst.
             */
            clawt_web_add(form, clawt_web_secret_field(
                field->label, field->key, field->hint));
            break;

        case CLAWT_FIELD_CHOICE:
            clawt_web_add(form, clawt_web_select_field(
                field->label, field->key, field->choices,
                field->choice_labels,
                value != NULL && *value != '\0'
                    ? value : clawt_integration_field_default(field)));
            break;

        case CLAWT_FIELD_FLAGS: {
            gsize c;

            clawt_web_add(form, clawt_web_text(field->label, "field-label"));

            for (c = 0; field->choices != NULL && field->choices[c] != NULL;
                 c++) {
                g_autofree gchar *member =
                    g_strdup_printf("%s.%s", field->key, field->choices[c]);

                HtmxDiv *one = clawt_web_switch_field(
                    field->choice_labels[c], member, NULL,
                    clawt_integration_field_has_flag(field, values,
                                                     field->choices[c]));

                /* one list: a switch moved sends the others with it */
                clawt_web_form_group(HTMX_NODE(one), field->key);
                clawt_web_add(form, one);
            }

            break;
        }

        case CLAWT_FIELD_LIST: {
            g_autofree gchar *joined =
                clawt_integration_field_list_text(values, field->key);

            clawt_web_add(form, clawt_web_field(
                field->label, field->key, joined, field->hint));
            break;
        }

        case CLAWT_FIELD_INT: {
            /*
             * Formatted rather than read as a string.  A port is a JSON
             * int on the wire and clawt_web_member() answers one with
             * its fallback, so every port would have rendered empty and
             * been saved back as zero.
             */
            g_autofree gchar *text = NULL;

            if (values != NULL && json_object_has_member(values, field->key))
                text = g_strdup_printf(
                    "%" G_GINT64_FORMAT,
                    clawt_web_member_int(values, field->key, 0));

            clawt_web_add(form, clawt_web_field(
                field->label, field->key, text,
                field->example != NULL ? field->example : field->hint));

            if (field->hint != NULL && field->example != NULL)
                clawt_web_add(form, clawt_web_text(field->hint,
                                                   "small muted"));
            break;
        }

        case CLAWT_FIELD_TEXT:
        default:
            clawt_web_add(form, clawt_web_field(
                field->label, field->key, value,
                field->example != NULL ? field->example : field->hint));

            if (field->hint != NULL && field->example != NULL)
                clawt_web_add(form, clawt_web_text(field->hint,
                                                   "small muted"));
            break;
        }
    }
}

/* The instance called @name in an integration.list reply, or NULL. */
static JsonObject *
find_integration(JsonNode *reply, const gchar *name)
{
    JsonArray *list = clawt_web_member_array(clawt_web_root(reply),
                                             "integrations");
    guint i;

    for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
        JsonObject *entry = json_array_get_object_element(list, i);

        if (g_strcmp0(clawt_web_member(entry, "name", ""), name) == 0)
            return entry;
    }

    return NULL;
}

/*
 * The settings form of one instance.  Apart from the page around it, so
 * that a save can draw it again to see what has changed meanwhile without
 * asking a homeserver how it signs people in.
 */
static HtmxForm *
integration_form(const gchar *name, JsonObject *found)
{
    g_autofree gchar *escaped = g_uri_escape_string(name, NULL, FALSE);
    g_autofree gchar *action = g_strdup_printf(
        "/settings/integrations/%s/save", escaped);
    g_autoptr(HtmxForm) form = clawt_web_form(action);
    g_autoptr(HtmxDiv) row = htmx_div_new();
    g_autoptr(HtmxButton) save = clawt_web_button("Save", "primary");

    clawt_web_add(form, clawt_web_switch_field(
        "Enabled", "enabled", NULL,
        clawt_web_member_bool(found, "enabled", TRUE)));

    add_integration_fields(HTMX_ELEMENT(form),
                           clawt_web_member(found, "type", ""), found);

    htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
    htmx_element_set_attribute(HTMX_ELEMENT(save), "type", "submit");
    htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(save));
    htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
    clawt_web_form_track(form);

    return (HtmxForm *)g_steal_pointer(&form);
}

static HtmxElement *
integration_editor(ClawtWebApp *app, const gchar *name,
                   const gchar *notice)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "integration.list",
                                                   NULL);
    JsonObject *found = find_integration(reply, name);
    const gchar *type = "";
    g_autofree gchar *escaped = g_uri_escape_string(name, NULL, FALSE);
    g_autoptr(HtmxDiv) card = NULL;
    HtmxElement *body;

    if (found == NULL) {
        clawt_web_add(box, clawt_web_empty("No such integration", NULL));

        return HTMX_ELEMENT(g_steal_pointer(&box));
    }

    /*
     * Above the form, because it is about what was just refused and the
     * form below it is where the fix goes.
     */
    if (notice != NULL && *notice != '\0')
        clawt_web_add(box, clawt_web_notice(notice, "bad"));

    type = clawt_web_member(found, "type", "");
    card = clawt_web_card(name, type);
    body = clawt_web_card_body(card);
    clawt_web_add(body, integration_form(name, found));
    htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));

    if (g_strcmp0(type, "matrix") == 0) {
        g_autofree gchar *saved_home =
            g_strdup(clawt_web_member(found, "homeserver", NULL));
        g_autofree gchar *saved_user =
            g_strdup(clawt_web_member(found, "user_id", NULL));
        g_autoptr(ClawtWebPayload) flows_payload = clawt_web_payload_new();
        g_autoptr(JsonNode) flows_reply = NULL;
        JsonArray *flows = NULL;
        gboolean want_password = TRUE;
        g_autoptr(HtmxDiv) login = clawt_web_card(
            "Sign in to Matrix",
            "The password, when this server accepts one, is used once and "
            "never stored. A browser sign-in opens the homeserver's page. "
            "What is kept is the access token, in a 0600 file under "
            "secrets.dir -- the config gets the path, not the token.");
        HtmxElement *login_body = clawt_web_card_body(login);
        g_autofree gchar *login_action = g_strdup_printf(
            "/settings/integrations/%s/matrix-login", escaped);
        g_autofree gchar *rooms_action = g_strdup_printf(
            "/settings/integrations/%s/matrix-rooms", escaped);
        guint f;

        /*
         * Copied above: this call replaces nothing the card still reads,
         * and the list reply stays in `reply`, but the homeserver and
         * user are what the forms post and must not depend on `found`
         * after another request.
         */
        clawt_web_payload_set(flows_payload, "integration", name);
        clawt_web_payload_set(flows_payload, "homeserver", saved_home);
        flows_reply = clawt_web_app_call(
            app, "integration.matrix_flows",
            clawt_web_payload_take(g_steal_pointer(&flows_payload)));

        if (flows_reply != NULL) {
            flows = clawt_web_member_array(clawt_web_root(flows_reply),
                                           "flows");

            if (flows != NULL && json_array_get_length(flows) > 0)
                want_password = FALSE;
        }

        for (f = 0; flows != NULL && f < json_array_get_length(flows); f++) {
            JsonObject *item = json_array_get_object_element(flows, f);

            if (g_strcmp0(clawt_web_member(item, "type", ""),
                          "password") == 0)
                want_password = TRUE;
        }

        if (want_password) {
            g_autoptr(HtmxForm) login_form = clawt_web_form(login_action);
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) go = clawt_web_button("Sign in", "primary");
            g_autoptr(HtmxInput) password =
                htmx_input_new(HTMX_INPUT_PASSWORD);
            g_autoptr(HtmxDiv) field = htmx_div_new();
            g_autoptr(HtmxLabel) label =
                htmx_label_new_with_text("Password");

            clawt_web_add(login_form, clawt_web_field(
                "Homeserver", "homeserver", saved_home,
                "https://matrix.example.org"));
            clawt_web_add(login_form, clawt_web_field(
                "User", "user", saved_user, "@bot:example.org"));

            htmx_element_add_class(HTMX_ELEMENT(field), "field");
            htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(label));
            htmx_input_set_name(password, "password");
            htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(password));
            htmx_node_add_child(HTMX_NODE(login_form), HTMX_NODE(field));

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(go));
            htmx_node_add_child(HTMX_NODE(login_form), HTMX_NODE(row));
            htmx_node_add_child(HTMX_NODE(login_body), HTMX_NODE(login_form));
        }

        for (f = 0; flows != NULL && f < json_array_get_length(flows); f++) {
            JsonObject *item = json_array_get_object_element(flows, f);
            const gchar *flow_type = clawt_web_member(item, "type", "");
            const gchar *flow_id = clawt_web_member(item, "id", NULL);
            const gchar *flow_name = clawt_web_member(item, "name", NULL);
            g_autoptr(HtmxForm) browser = NULL;
            g_autoptr(HtmxButton) go = NULL;

            if (g_strcmp0(flow_type, "sso") != 0 &&
                g_strcmp0(flow_type, "oidc") != 0)
                continue;

            browser = clawt_web_form(login_action);
            clawt_web_add(browser, htmx_input_new_hidden("flow", flow_type));
            clawt_web_add(browser,
                          htmx_input_new_hidden("homeserver",
                                                saved_home != NULL
                                                    ? saved_home : ""));

            if (g_strcmp0(flow_type, "sso") == 0 && flow_id != NULL)
                clawt_web_add(browser, htmx_input_new_hidden("idp", flow_id));

            go = clawt_web_button(
                (flow_name != NULL && flow_name[0] != '\0')
                    ? flow_name : "Sign in in the browser",
                "default");
            htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
            clawt_web_add(browser, g_steal_pointer(&go));
            htmx_node_add_child(HTMX_NODE(login_body), HTMX_NODE(browser));
        }

        clawt_web_add(login_body, clawt_web_post_button(
            "List its rooms", rooms_action, "default", NULL));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(login));

        /* Device verification and cross-signing (web-matrix-verify.c). */
        clawt_web_add(box, clawt_web_matrix_verify_card(app, name));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

/* ── Connector key ───────────────────────────────────────────────── */

static HtmxResponse *
on_connector_key(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "connector");
    const gchar *key = clawt_web_form_value(request, "key");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;

    if (key == NULL || *key == '\0')
        return clawt_web_redirect(request, "/settings/connectors");

    clawt_web_payload_set(payload, "name", name);
    clawt_web_payload_set(payload, "key", key);

    reply = clawt_web_app_call(app, "connector.key",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        return clawt_web_connectors_problem(app, request,
                                            clawt_web_app_last_error(app));

    /*
     * Redirected rather than re-rendered, so the key is not left in a
     * form field on a page that stays open, and a refresh does not post
     * it a second time.
     */
    return clawt_web_redirect(request, "/settings/connectors");
}

/* ── Routes ──────────────────────────────────────────────────────── */

/* ── Editing a workspace file ────────────────────────────────────── */

/*
 * The GTK client opens these in $EDITOR, which is a program on the
 * machine somebody is sitting at. A browser reached over the network has
 * no such thing, so the file comes over the wire and goes back the same
 * way -- agent.file_read and agent.file_write exist for this and nothing
 * else.
 */

/* The form over one file's text, tracked. */
static HtmxForm *
file_form(const gchar *agent_id, const gchar *name, const gchar *content)
{
    g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL, FALSE);
    g_autofree gchar *action = g_strdup_printf("/a/%s/file", escaped);
    g_autofree gchar *back = clawt_web_agent_url(agent_id, CLAWT_PAGE_AGENT);
    g_autoptr(HtmxForm) form = clawt_web_form(action);
    g_autoptr(HtmxDiv) row = htmx_div_new();
    g_autoptr(HtmxButton) save = clawt_web_button("Save", "primary");
    g_autoptr(HtmxA) cancel = htmx_a_new_with_href(back);

    clawt_web_add(form, clawt_web_hidden("name", name));
    clawt_web_add(form, clawt_web_textarea_field("Contents", "content",
                                                 content, 24));

    htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
    htmx_element_set_attribute(HTMX_ELEMENT(save), "type", "submit");
    htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(save));

    htmx_element_add_class(HTMX_ELEMENT(cancel), "btn");
    htmx_node_set_text_content(HTMX_NODE(cancel), "Back");
    htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(cancel));

    htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
    clawt_web_form_track(form);

    return (HtmxForm *)g_steal_pointer(&form);
}

static JsonNode *
read_file(ClawtWebApp *app, const gchar *agent_id, const gchar *name)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();

    clawt_web_payload_set(payload, "agent", agent_id);
    clawt_web_payload_set(payload, "name", name);

    return clawt_web_app_call(app, "agent.file_read",
                              clawt_web_payload_take(
                                  g_steal_pointer(&payload)));
}

/* One file's editor, with @problem over it when a save was refused. */
static HtmxResponse *
file_page(ClawtWebApp *app, HtmxRequest *request, const gchar *agent_id,
          const gchar *name, const gchar *problem)
{
    g_autofree gchar *said = g_strdup(problem);
    g_autoptr(JsonNode) reply = read_file(app, agent_id, name);
    JsonObject *root = clawt_web_root(reply);
    g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
    g_autoptr(HtmxDiv) pad = htmx_div_new();
    g_autoptr(HtmxDiv) card = NULL;
    g_autofree gchar *html = NULL;

    if (reply == NULL)
        return clawt_web_error_page(app, request, agent_id,
                                    CLAWT_PAGE_AGENT,
                                    said != NULL
                                    ? said : clawt_web_app_last_error(app));

    htmx_element_add_class(view, "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");

    if (said != NULL) {
        clawt_web_form_refuse(request);
        clawt_web_add(pad, clawt_web_notice(said, "bad"));
    }

    clawt_web_add(pad, clawt_web_section_title(name));

    /*
     * A file clawtilla writes into has a marked region it owns and
     * nothing else. Saying so here is what stops somebody editing
     * the managed half and wondering why it comes back.
     */
    clawt_web_add(pad, clawt_web_text(
        "This is the agent's own file. Where clawtilla manages part "
        "of one, it owns only the region between its BEGIN and END "
        "markers and rewrites that on every start -- the rest is "
        "yours.", "lede"));

    card = clawt_web_card(name, clawt_web_member(root, "path", NULL));
    clawt_web_add(clawt_web_card_body(card),
                  file_form(agent_id, name,
                            clawt_web_member(root, "content", "")));
    htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(card));
    htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

    html = clawt_web_page(app, agent_id, CLAWT_PAGE_AGENT, view, request);

    return clawt_web_html_response(html);
}

static HtmxResponse *
on_file_editor(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *name = htmx_request_get_query_param(request, "name");
    g_autoptr(HtmxElement) view = NULL;
    g_autoptr(HtmxDiv) pad = NULL;
    g_autofree gchar *html = NULL;

    if (name != NULL && *name != '\0')
        return file_page(app, request, agent_id, name, NULL);

    view = HTMX_ELEMENT(htmx_main_new());
    pad = htmx_div_new();
    htmx_element_add_class(view, "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");
    clawt_web_add(pad, clawt_web_section_title("Workspace files"));
    clawt_web_add_files_card(app, HTMX_ELEMENT(pad), agent_id);
    htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

    html = clawt_web_page(app, agent_id, CLAWT_PAGE_AGENT, view, request);

    return clawt_web_html_response(html);
}

static HtmxResponse *
on_file_save(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *name = clawt_web_form_value(request, "name");
    const gchar *content = clawt_web_form_value(request, "content");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) now = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *said = NULL;

    /*
     * Nothing typed is nothing to write -- never an empty file, which is
     * what a post without its text would otherwise make of it.
     */
    if (name == NULL || content == NULL)
        return clawt_web_after_action(app, request, agent_id,
                                      CLAWT_PAGE_AGENT, "Nothing changed.");

    now = read_file(app, agent_id, name);

    if (now != NULL) {
        g_autofree gchar *stale = clawt_web_form_stale(
            request, HTMX_ELEMENT(file_form(
                agent_id, name,
                clawt_web_member(clawt_web_root(now), "content", ""))));

        if (stale != NULL)
            return file_page(app, request, agent_id, name, stale);
    }

    clawt_web_payload_set(payload, "agent", agent_id);
    clawt_web_payload_set(payload, "name", name);
    clawt_web_payload_set(payload, "content", content);

    reply = clawt_web_app_call(app, "agent.file_write",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        return file_page(app, request, agent_id, name,
                         clawt_web_app_last_error(app));

    said = g_strdup_printf(
        "Saved %s. An agent reads its identity files when its session "
        "starts, so restart it for this to reach the running one.", name);

    return clawt_web_after_action(app, request, agent_id,
                                  CLAWT_PAGE_AGENT, said);
}

/* ── The fleet at a glance ───────────────────────────────────────── */

/*
 * What /agents shows: who is in the fleet, without picking one.
 */
static HtmxResponse *
on_fleet(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "agent.list", NULL);
    g_autoptr(JsonNode) teams = clawt_web_app_call(app, "team.list", NULL);
    g_autoptr(JsonNode) incidents = clawt_web_app_call(app, "incident.list",
                                                      NULL);
    JsonArray *agents = clawt_web_member_array(clawt_web_root(reply),
                                               "agents");
    g_autoptr(HtmxDiv) view = htmx_div_new();
    g_autoptr(HtmxDiv) pad = htmx_div_new();
    g_autoptr(HtmxElement) wrap = HTMX_ELEMENT(htmx_div_new());
    g_autoptr(HtmxTable) table = htmx_table_new();
    g_autoptr(HtmxThead) head = htmx_thead_new();
    g_autoptr(HtmxTbody) rows = htmx_tbody_new();
    g_autofree gchar *html = NULL;
    guint i;

    (void)params;

    htmx_element_add_class(HTMX_ELEMENT(view), "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");

    clawt_web_add(pad, clawt_web_section_title("The fleet"));
    clawt_web_warnings(HTMX_ELEMENT(pad), teams);
    {
        JsonArray *open = clawt_web_member_array(clawt_web_root(incidents),
                                                 "incidents");
        guint n;

        for (n = 0; open != NULL && n < json_array_get_length(open); n++) {
            g_autofree gchar *text = clawt_container_oom_notice(
                json_array_get_object_element(open, n));

            if (text != NULL)
                clawt_web_add(pad, clawt_web_notice(text, "bad"));
        }
    }

    {
        g_autoptr(HtmxTr) tr = htmx_tr_new();

        clawt_web_add(tr, htmx_th_new_with_text("Agent"));
        clawt_web_add(tr, htmx_th_new_with_text("State"));
        clawt_web_add(tr, htmx_th_new_with_text("Team"));
        clawt_web_add(tr, htmx_th_new_with_text("Model"));
        clawt_web_add(tr, htmx_th_new_with_text("Computer"));
        clawt_web_add(tr, htmx_th_new_with_text("Limits"));
        clawt_web_add(tr, htmx_th_new_with_text("Use"));
        clawt_web_add(tr, htmx_th_new_with_text("Queue"));
        htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(tr));
    }

    for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
        JsonObject *agent = json_array_get_object_element(agents, i);
        const gchar *id = clawt_web_member(agent, "id", "?");
        const gchar *state = clawt_web_member(agent, "state", "?");
        g_autoptr(HtmxTr) tr = htmx_tr_new();
        g_autoptr(HtmxTd) name_cell = htmx_td_new();
        g_autofree gchar *url = clawt_web_agent_url(id,
                                                    CLAWT_PAGE_CHAT);
        g_autofree gchar *depth = g_strdup_printf(
            "%" G_GINT64_FORMAT,
            clawt_web_member_int(agent, "mailbox_depth", 0));

        {
            g_autoptr(HtmxA) link = htmx_a_new_with_href(url);

            htmx_node_set_text_content(
                HTMX_NODE(link), clawt_web_member(agent, "name", id));
            htmx_node_add_child(HTMX_NODE(name_cell), HTMX_NODE(link));
        }

        htmx_node_add_child(HTMX_NODE(tr), HTMX_NODE(name_cell));

        {
            g_autoptr(HtmxTd) cell = htmx_td_new();

            clawt_web_add(cell, clawt_web_badge(
                state, clawt_web_state_tone(state)));
            htmx_node_add_child(HTMX_NODE(tr), HTMX_NODE(cell));
        }

        clawt_web_add(tr, htmx_td_new_with_text(
            clawt_web_member(agent, "team", "—")));
        clawt_web_add(tr, htmx_td_new_with_text(
            clawt_web_member(agent, "model", "—")));
        clawt_web_add(tr, htmx_td_new_with_text(
            clawt_web_member(agent, "computer", "none")));
        {
            g_autofree gchar *limits = clawt_container_limits_summary(
                json_object_has_member(agent, "container_limits")
                    ? json_object_get_object_member(agent, "container_limits")
                    : NULL);
            g_autofree gchar *use = clawt_container_usage_summary(
                json_object_has_member(agent, "container_usage")
                    ? json_object_get_object_member(agent, "container_usage")
                    : NULL);

            clawt_web_add(tr, htmx_td_new_with_text(
                (limits != NULL && *limits != '\0') ? limits : "—"));
            clawt_web_add(tr, htmx_td_new_with_text(
                (use != NULL && *use != '\0') ? use : "—"));
        }

        {
            g_autoptr(HtmxTd) cell = htmx_td_new_with_text(depth);

            htmx_element_add_class(HTMX_ELEMENT(cell), "num");
            htmx_node_add_child(HTMX_NODE(tr), HTMX_NODE(cell));
        }

        htmx_node_add_child(HTMX_NODE(rows), HTMX_NODE(tr));
    }

    htmx_node_add_child(HTMX_NODE(table), HTMX_NODE(head));
    htmx_node_add_child(HTMX_NODE(table), HTMX_NODE(rows));
    htmx_element_add_class(wrap, "table-wrap");
    htmx_node_add_child(HTMX_NODE(wrap), HTMX_NODE(table));
    htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(wrap));
    htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

    html = clawt_web_shell_page(app, "Fleet", HTMX_ELEMENT(view), request);

    return clawt_web_html_response(html);
}

static HtmxResponse *
on_files_page(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
    g_autoptr(HtmxDiv) pad = htmx_div_new();
    g_autofree gchar *html = NULL;

    htmx_element_add_class(view, "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");

    clawt_web_add(pad, clawt_web_section_title("Workspace files"));
    clawt_web_add_files_card(app, HTMX_ELEMENT(pad), agent_id);
    htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

    html = clawt_web_page(app, agent_id, CLAWT_PAGE_AGENT, view, request);

    return clawt_web_html_response(html);
}



static HtmxResponse *
on_memories(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *query = clawt_web_form_value(request, "q");

    /*
     * From the query string too, because /memory <words> arrives as a
     * redirect rather than as a form post.
     */
    if (query == NULL)
        query = htmx_request_get_query_param(request, "q");
    g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
    g_autoptr(HtmxDiv) pad = htmx_div_new();
    g_autofree gchar *html = NULL;

    htmx_element_add_class(view, "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");

    clawt_web_add(pad, clawt_web_section_title("Memories"));
    clawt_web_add_memory_card(app, HTMX_ELEMENT(pad), agent_id, query);
    htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

    html = clawt_web_page(app, agent_id, CLAWT_PAGE_AGENT, view, request);

    return clawt_web_html_response(html);
}

static HtmxResponse *
integration_page(ClawtWebApp *app, HtmxRequest *request, const gchar *name,
                 const gchar *problem)
{
    /* copied: drawing the editor asks the daemon, which frees last_error */
    g_autofree gchar *said = g_strdup(problem);
    g_autoptr(HtmxElement) content = integration_editor(app, name, said);
    g_autofree gchar *html = NULL;
    g_autoptr(HtmxDiv) wrap = htmx_div_new();
    g_autoptr(HtmxDiv) pad = htmx_div_new();
    g_autoptr(HtmxA) back = htmx_a_new_with_href("/settings/integrations");

    htmx_element_add_class(HTMX_ELEMENT(wrap), "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");
    clawt_web_add(pad, clawt_web_section_title(name));

    htmx_element_add_class(HTMX_ELEMENT(back), "btn");
    htmx_node_set_text_content(HTMX_NODE(back), "← Integrations");
    htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(back));
    htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(content));
    htmx_node_add_child(HTMX_NODE(wrap), HTMX_NODE(pad));

    html = clawt_web_shell_page(app, name, HTMX_ELEMENT(wrap), request);

    return clawt_web_html_response(html);
}

static HtmxResponse *
on_integration_editor(HtmxRequest *request, GHashTable *params,
                      gpointer user_data)
{
    g_autofree gchar *name = clawt_web_param(params, "integration");

    return integration_page(user_data, request, name,
                            htmx_request_get_query_param(request, "problem"));
}

/* A save that wrote nothing: the editor again, as it was filled in. */
static HtmxResponse *
refuse_integration(ClawtWebApp *app, HtmxRequest *request, const gchar *name,
                   const gchar *problem)
{
    clawt_web_form_refuse(request);

    return integration_page(app, request, name, problem);
}

/*
 * A `when_key`'s value as the form being saved has it.
 *
 * Read from the submitted form rather than from the stored instance:
 * somebody who changed the backend and pressed Save in one go would
 * otherwise have their new fields judged against the old backend, and
 * every one of them dropped.
 */
static const gchar *
form_when_value(HtmxRequest *request, const gchar *type,
                const gchar *when_key)
{
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;
    const gchar *submitted;

    if (when_key == NULL)
        return NULL;

    /* As posted, moved or not: this asks what the page was showing. */
    submitted = htmx_request_get_form_value(request, when_key);

    if (submitted != NULL && *submitted != '\0')
        return submitted;

    for (i = 0, list = clawt_integration_fields(type, &n); i < n; i++) {
        if (g_strcmp0(list[i].key, when_key) == 0)
            return clawt_integration_field_default(&list[i]);
    }

    return NULL;
}

/*
 * Back to an integration's editor, with @problem on it when there is one.
 *
 * Every way of changing an integration ends here, so a refusal is said on
 * the page that comes back.  Three handlers dropped the daemon's answer
 * and redirected as if it had been yes: the change was gone and the page
 * looked saved (VENTURE #1001).
 */
static HtmxResponse *
back_to_integration(HtmxRequest *request, const gchar *name,
                    const gchar *problem)
{
    g_autofree gchar *escaped = g_uri_escape_string(name, NULL, FALSE);
    g_autofree gchar *said = (problem != NULL)
        ? g_uri_escape_string(problem, NULL, FALSE) : NULL;
    g_autofree gchar *url = (said != NULL)
        ? g_strdup_printf("/settings/integrations/%s?problem=%s", escaped,
                          said)
        : g_strdup_printf("/settings/integrations/%s", escaped);

    return clawt_web_redirect(request, url);
}

static HtmxResponse *
on_integration_save(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "integration");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) list = clawt_web_app_call(app, "integration.list",
                                                  NULL);
    JsonObject *found = find_integration(list, name);
    g_autoptr(JsonNode) changes = NULL;
    g_autoptr(JsonNode) reply = NULL;
    const gchar *type = "";
    gsize i;

    if (found != NULL) {
        g_autofree gchar *stale = clawt_web_form_stale(
            request, HTMX_ELEMENT(integration_form(name, found)));

        if (stale != NULL)
            return refuse_integration(app, request, name, stale);

        type = clawt_web_member(found, "type", "");
    }

    clawt_web_payload_set(payload, "name", name);

    if (clawt_web_form_had(request, "enabled"))
        clawt_web_payload_set_bool(payload, "enabled",
                                   clawt_web_form_flag(request, "enabled"));

    /*
     * The same table the form was drawn from.
     *
     * This used to walk the schema for `agents.integrations.<type>.*`,
     * which does not exist for mcp, notify or connector -- so those
     * three saved nothing at all, silently, having also rendered no
     * fields to save.  It skipped BOOLEAN outright, so matrix's
     * `require_mention` could never be turned on either, and it sent a
     * secret as a plain member, which the daemon drops on the floor
     * because a secret is written by naming its reference.
     *
     * Reading the fields rather than the schema also means only what was
     * *shown* is saved: a conditional field left out of the form is left
     * out of the payload, instead of arriving as an empty string that
     * clears whatever was there.
     */
    {
        const ClawtIntegrationField *form_fields;
        g_autoptr(JsonArray) secrets = json_array_new();
        gsize n = 0;

        form_fields = clawt_integration_fields(type, &n);

        for (i = 0; i < n; i++) {
            const ClawtIntegrationField *field = &form_fields[i];
            const gchar *when = form_when_value(request, type,
                                                field->when_key);
            const gchar *value;

            if (!clawt_integration_field_applies(field, when))
                continue;

            if (field->kind == CLAWT_FIELD_BOOLEAN) {
                if (clawt_web_form_had(request, field->key))
                    clawt_web_payload_set_bool(
                        payload, field->key,
                        clawt_web_form_flag(request, field->key));
                continue;
            }

            if (field->kind == CLAWT_FIELD_FLAGS) {
                g_autoptr(GPtrArray) chosen = g_ptr_array_new();
                gboolean moved = FALSE;
                gsize c;

                for (c = 0; field->choices != NULL &&
                            field->choices[c] != NULL; c++) {
                    g_autofree gchar *member = g_strdup_printf(
                        "%s.%s", field->key, field->choices[c]);

                    if (clawt_web_form_flag(request, member))
                        g_ptr_array_add(chosen,
                                        (gpointer)field->choices[c]);

                    moved = moved || clawt_web_form_had(request, member);
                }

                g_ptr_array_add(chosen, NULL);

                /* One list, so one switch moved sends all of them. */
                if (moved)
                    clawt_web_payload_set_list(
                        payload, field->key,
                        (const gchar *const *)chosen->pdata);
                continue;
            }

            value = clawt_web_form_value(request, field->key);

            if (value == NULL)
                continue;

            if (field->kind == CLAWT_FIELD_SECRET) {
                g_autoptr(GError) error = NULL;

                /*
                 * Refused rather than saved as-is: the daemon would drop
                 * a plain value silently, and somebody would go looking
                 * for a broken integration rather than a rejected field.
                 */
                if (!clawt_integration_field_add_secret(field, secrets, value,
                                                        &error))
                    return refuse_integration(app, request, name,
                                              error->message);

                continue;
            }

            if (field->kind == CLAWT_FIELD_LIST) {
                g_auto(GStrv) parts =
                    clawt_integration_field_split_list(value);

                clawt_web_payload_set_list(payload, field->key,
                                           (const gchar *const *)parts);
                continue;
            }

            if (field->kind == CLAWT_FIELD_INT) {
                g_autoptr(GError) error = NULL;

                /* empty is the default, never 0: the library's rule */
                if (!clawt_web_payload_set_int_field(payload, field, value,
                                                     &error))
                    return refuse_integration(app, request, name,
                                              error->message);

                continue;
            }

            clawt_web_payload_set(payload, field->key, value);
        }

        clawt_web_payload_set_secrets(payload, secrets);
    }

    changes = clawt_web_payload_take(g_steal_pointer(&payload));

    /* Its name and nothing else: the form was sent as it was drawn. */
    if (json_object_get_size(json_node_get_object(changes)) == 1)
        return back_to_integration(request, name, NULL);

    reply = clawt_web_app_call(app, "integration.update",
                               g_steal_pointer(&changes));

    if (reply == NULL)
        return refuse_integration(app, request, name,
                                  clawt_web_app_last_error(app));

    return back_to_integration(request, name,
                               clawt_web_app_last_refusal(app));
}

static HtmxResponse *
matrix_browser_page(ClawtWebApp *app, HtmxRequest *request,
                    const gchar *name, const gchar *authorize_url,
                    const gchar *flow_id)
{
    g_autofree gchar *escaped = g_uri_escape_string(name, NULL, FALSE);
    g_autofree gchar *action = g_strdup_printf(
        "/settings/integrations/%s/matrix-login-await", escaped);
    g_autoptr(HtmxDiv) wrap = htmx_div_new();
    g_autoptr(HtmxDiv) pad = htmx_div_new();
    g_autoptr(HtmxDiv) card = clawt_web_card(
        "Sign in to Matrix",
        "Open this page, approve the sign-in, then confirm here. The "
        "token is written on the daemon and is not in this page.");
    HtmxElement *body = clawt_web_card_body(card);
    g_autoptr(HtmxA) link = htmx_a_new_with_href(
        authorize_url != NULL ? authorize_url : "");
    g_autoptr(HtmxForm) form = clawt_web_form(action);
    g_autoptr(HtmxButton) go = clawt_web_button("I have signed in", "primary");
    g_autofree gchar *html = NULL;

    htmx_element_add_class(HTMX_ELEMENT(wrap), "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");
    htmx_element_set_attribute(HTMX_ELEMENT(link), "target", "_blank");
    htmx_node_set_text_content(HTMX_NODE(link),
                               authorize_url != NULL ? authorize_url
                                                     : "(no URL)");
    clawt_web_add(body, g_steal_pointer(&link));
    clawt_web_add(form, htmx_input_new_hidden("flow",
                                              flow_id != NULL ? flow_id
                                                              : ""));
    htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
    clawt_web_add(form, g_steal_pointer(&go));
    clawt_web_add(body, g_steal_pointer(&form));
    htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(card));
    htmx_node_add_child(HTMX_NODE(wrap), HTMX_NODE(pad));

    html = clawt_web_shell_page(app, "Sign in to Matrix",
                                HTMX_ELEMENT(wrap), request);

    return clawt_web_html_response(html);
}

static HtmxResponse *
on_matrix_login(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "integration");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    const gchar *flow = clawt_web_form_value(request, "flow");
    gboolean browser = g_strcmp0(flow, "sso") == 0 ||
                       g_strcmp0(flow, "oidc") == 0;

    clawt_web_payload_set(payload, "integration", name);
    clawt_web_payload_set(payload, "homeserver",
                          clawt_web_form_value(request, "homeserver"));

    if (browser) {
        const gchar *idp = clawt_web_form_value(request, "idp");

        clawt_web_payload_set(payload, "flow", flow);

        if (idp != NULL && idp[0] != '\0')
            clawt_web_payload_set(payload, "idp", idp);
    } else {
        clawt_web_payload_set(payload, "user",
                              clawt_web_form_value(request, "user"));
        clawt_web_payload_set(payload, "password",
                              clawt_web_form_value(request, "password"));
    }

    /*
     * The reply names the file the token was written to, or the URL to
     * open, and never the token. Handing a live credential back to the
     * client that asked for the login would put it in every client's
     * memory and in every transcript of this exchange.
     */
    reply = clawt_web_app_call(app, "integration.matrix_login",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        return refuse_integration(app, request, name,
                                  clawt_web_app_last_error(app));

    if (browser) {
        g_autofree gchar *authorize = NULL;
        g_autofree gchar *flow_id = NULL;
        JsonObject *root = clawt_web_root(reply);

        /*
         * Copied before the page is built. The next request this process
         * makes must not be what the link and the hidden field still
         * point at.
         */
        if (root != NULL) {
            authorize = g_strdup(clawt_web_member(root, "authorize_url",
                                                  NULL));
            flow_id = g_strdup(clawt_web_member(root, "flow", NULL));
        }

        return matrix_browser_page(app, request, name, authorize, flow_id);
    }

    return back_to_integration(request, name, NULL);
}

/* The sign-in ended, or did not: @data is the integration's name. */
static HtmxResponse *
matrix_login_answered(ClawtWebApp *app, HtmxRequest *request, JsonNode *reply,
                      const GError *error, gpointer data)
{
    (void)app;
    (void)reply;

    return back_to_integration(request, data,
                               error != NULL ? error->message : NULL);
}

static HtmxResponse *
on_matrix_login_await(HtmxRequest *request, GHashTable *params,
                      gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();

    clawt_web_payload_set(payload, "flow",
                          clawt_web_form_value(request, "flow"));

    /*
     * Ten minutes: the person is in the homeserver's page, and the
     * daemon's redirect listener gives up at the same bound.  The token
     * stays on the daemon.
     */
    return clawt_web_app_call_deferred(
        app, request, "integration.matrix_login_await",
        clawt_web_payload_take(g_steal_pointer(&payload)), 600,
        matrix_login_answered, clawt_web_param(params, "integration"),
        g_free);
}

static HtmxResponse *
on_matrix_rooms(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "integration");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxDiv) wrap = htmx_div_new();
    g_autoptr(HtmxDiv) pad = htmx_div_new();
    g_autoptr(HtmxDiv) card = NULL;
    HtmxElement *body;
    JsonArray *rooms;
    g_autofree gchar *html = NULL;
    g_autofree gchar *failure = NULL;
    guint i;

    clawt_web_payload_set(payload, "integration", name);

    reply = clawt_web_app_call(app, "integration.matrix_rooms",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    /* Copied now; the app frees it on its next call. */
    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    htmx_element_add_class(HTMX_ELEMENT(wrap), "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");
    clawt_web_add(pad, clawt_web_section_title("Rooms"));

    card = clawt_web_card(name, "Rooms this account is in.");
    body = clawt_web_card_body(card);
    rooms = clawt_web_member_array(clawt_web_root(reply), "rooms");

    if (failure != NULL)
        clawt_web_add(body, clawt_web_notice(failure, "bad"));
    else if (rooms == NULL || json_array_get_length(rooms) == 0)
        clawt_web_add(body, clawt_web_empty("No rooms", NULL));

    for (i = 0; rooms != NULL && i < json_array_get_length(rooms); i++) {
        JsonObject *room = json_array_get_object_element(rooms, i);
        g_autoptr(HtmxDiv) row = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(row), "list-item");
        clawt_web_add(row, clawt_web_text(
            clawt_web_member(room, "name",
                             clawt_web_member(room, "id", "?")), NULL));
        clawt_web_add(row, clawt_web_text(
            clawt_web_member(room, "id", ""), "small muted mono"));
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
    }

    htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(card));
    htmx_node_add_child(HTMX_NODE(wrap), HTMX_NODE(pad));

    html = clawt_web_shell_page(app, "Rooms", HTMX_ELEMENT(wrap), request);

    return clawt_web_html_response(html);
}

/*
 * "Mark as read" from an agent row's menu: the operator's conversation
 * with it, read for every client through `room.read`.
 *
 * The page that comes back is the one being read -- the agent whose chat
 * was on screen -- not the agent marked, because marking a conversation
 * read is not opening it; somebody tidying the list from another
 * agent's chat should still be in that chat afterwards.
 */
static HtmxResponse *
on_mark_read(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    g_autofree gchar *viewing = g_strdup(clawt_web_app_get_viewing(app));
    ClawtWebPayload *payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;

    clawt_web_payload_set(payload, "agent", agent_id);
    reply = clawt_web_app_call(app, "room.read",
                               clawt_web_payload_take(payload));

    if (reply == NULL)
        return clawt_web_error_page(app, request, viewing, CLAWT_PAGE_CHAT,
                                    clawt_web_app_last_error(app));

    return clawt_web_after_action(app, request, viewing, CLAWT_PAGE_CHAT,
                                  NULL);
}

/*
 * "Mute notifications" / "Unmute" from an agent row's menu, for every
 * client: the agent's notices arrive read, its counts leave every total,
 * and the push and desktop notifiers skip it.  Back to the page being
 * read, as Mark as read does.
 */
static HtmxResponse *
on_mute(HtmxRequest *request, GHashTable *params, gpointer user_data,
        gboolean mute)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    g_autofree gchar *viewing = g_strdup(clawt_web_app_get_viewing(app));
    ClawtWebPayload *payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;

    clawt_web_payload_set(payload, "agent", agent_id);
    reply = clawt_web_app_call(app, mute ? "notice.mute" : "notice.unmute",
                               clawt_web_payload_take(payload));

    /* the sidebar drawn next reads the new mute, not the old list */
    clawt_web_app_notices_changed(app);

    if (reply == NULL)
        return clawt_web_error_page(app, request, viewing, CLAWT_PAGE_CHAT,
                                    clawt_web_app_last_error(app));

    return clawt_web_after_action(app, request, viewing, CLAWT_PAGE_CHAT,
                                  NULL);
}

static HtmxResponse *
on_mute_agent(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    return on_mute(request, params, user_data, TRUE);
}

static HtmxResponse *
on_unmute_agent(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    return on_mute(request, params, user_data, FALSE);
}

/* "Mark all as read" from the head of the list: every conversation. */
static HtmxResponse *
on_mark_all_read(HtmxRequest *request, GHashTable *params,
                 gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *viewing = g_strdup(clawt_web_app_get_viewing(app));
    ClawtWebPayload *payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;

    (void)params;

    clawt_web_payload_set_bool(payload, "all", TRUE);
    reply = clawt_web_app_call(app, "room.read",
                               clawt_web_payload_take(payload));

    if (reply == NULL)
        return clawt_web_error_page(app, request, viewing, CLAWT_PAGE_CHAT,
                                    clawt_web_app_last_error(app));

    return clawt_web_after_action(app, request, viewing, CLAWT_PAGE_CHAT,
                                  NULL);
}

void
clawt_web_register_extras(HtmxRouter *router, ClawtWebApp *app)
{
    htmx_router_post(router, "/a/:id/reorder", on_reorder, app);
    htmx_router_post(router, "/a/:id/read", on_mark_read, app);
    htmx_router_post(router, "/a/:id/mute", on_mute_agent, app);
    htmx_router_post(router, "/a/:id/unmute", on_unmute_agent, app);
    htmx_router_post(router, "/read-all", on_mark_all_read, app);
    htmx_router_post(router, "/a/:id/team", on_set_team, app);
    htmx_router_post(router, "/a/:id/attach/remove", on_attach_remove, app);
    htmx_router_post(router, "/a/:id/memories", on_memories, app);
    htmx_router_get(router, "/a/:id/memories", on_memories, app);
    htmx_router_get(router, "/a/:id/file", on_file_editor, app);
    htmx_router_post(router, "/a/:id/file", on_file_save, app);
    htmx_router_get(router, "/a/:id/files", on_files_page, app);
    htmx_router_get(router, "/fleet", on_fleet, app);

    htmx_router_get(router, "/settings/integrations/:integration",
                    on_integration_editor, app);
    htmx_router_post(router, "/settings/integrations/:integration/save",
                     on_integration_save, app);
    htmx_router_post(router,
                     "/settings/integrations/:integration/matrix-login",
                     on_matrix_login, app);
    htmx_router_post(router,
                     "/settings/integrations/:integration/matrix-login-await",
                     on_matrix_login_await, app);
    htmx_router_post(router,
                     "/settings/integrations/:integration/matrix-rooms",
                     on_matrix_rooms, app);
    htmx_router_post(router, "/settings/connectors/:connector/key",
                     on_connector_key, app);
}
