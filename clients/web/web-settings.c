/*
 * web-settings.c - Everything behind the Settings link
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The same six pages the GTK client's preferences dialog has: VM images,
 * teams, spending, integrations, connectors and appearance.  Appearance
 * is the one that belongs to the browser rather than to the fleet, for
 * the same reason it belongs to the client there -- fonts and a theme are
 * about the screen somebody is sitting at, not about the agents.
 */

#include "web-pages.h"

#include <string.h>

typedef struct {
    const gchar *slug;
    const gchar *title;
    const gchar *summary;
} SettingsPage;

static const SettingsPage settings_pages[] = {
    { "fleet",        "Fleet",
      "Hold the fleet before a restart: stop delivery, let the turns "
      "that are running finish." },
    { "images",       "VM images",
      "Disk images a VM agent can boot. clawtilla ships none: a VM with "
      "no image defines, starts, and boots nothing." },
    { "teams",        "Teams",
      "Who may hand work to whom." },
    { "projects",     "Projects",
      "What the work is for, where it lives, and what it may spend." },
    { "history",      "History",
      "Every version of the config, the persona files and the skills." },
    { "pack",         "Export & import",
      "The fleet as a directory, for another machine or as a template." },
    { "folders",      "Shared folders",
      "Directories every agent's computer gets." },
    { "spending",     "Spending",
      "What the fleet has cost, per agent." },
    { "orchestration", "Orchestration",
      "How agents talk to each other: whether an answer that only "
      "acknowledges wakes the agent that asked." },
    { "integrations", "Integrations",
      "Matrix, email, webhooks and notifications." },
    { "connectors",   "Connectors",
      "Outside services an agent can reach, and the credentials for them." },
    { "appearance",   "Appearance",
      "How this browser draws the client." },
    { "connections",  "Connections",
      "Which daemon this server talks to." },
    { "devices",      "Devices",
      "Laptops and phones holding a token of their own for this daemon." },
    { "federation",   "Federation",
      "Other fleets linked with this one: invites, tiers, tags." }
};

/* ── The frame ───────────────────────────────────────────────────── */

static HtmxElement *
settings_shell(const gchar *current, HtmxElement *content)
{
    g_autoptr(HtmxDiv) page = htmx_div_new();
    g_autoptr(HtmxElement) nav = HTMX_ELEMENT(htmx_nav_new());
    g_autoptr(HtmxDiv) pad = htmx_div_new();
    guint i;

    htmx_element_add_class(HTMX_ELEMENT(page), "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");

    clawt_web_add(pad, clawt_web_section_title("Settings"));

    htmx_element_add_class(nav, "tabs");

    {
        g_autoptr(HtmxA) back = htmx_a_new_with_href("/");

        htmx_element_add_class(HTMX_ELEMENT(back), "tab");
        htmx_node_set_text_content(HTMX_NODE(back), "← Fleet");
        htmx_node_add_child(HTMX_NODE(nav), HTMX_NODE(back));
    }

    for (i = 0; i < G_N_ELEMENTS(settings_pages); i++) {
        g_autofree gchar *url = g_strdup_printf("/settings/%s",
                                                settings_pages[i].slug);
        g_autoptr(HtmxA) tab = htmx_a_new_with_href(url);

        htmx_element_add_class(HTMX_ELEMENT(tab), "tab");
        htmx_node_set_text_content(HTMX_NODE(tab), settings_pages[i].title);

        if (g_strcmp0(settings_pages[i].slug, current) == 0)
            htmx_element_set_attribute(HTMX_ELEMENT(tab), "aria-current",
                                       "page");

        htmx_node_add_child(HTMX_NODE(nav), HTMX_NODE(tab));
    }

    htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(nav));

    for (i = 0; i < G_N_ELEMENTS(settings_pages); i++) {
        if (g_strcmp0(settings_pages[i].slug, current) != 0)
            continue;

        if (settings_pages[i].summary != NULL)
            clawt_web_add(pad, clawt_web_text(settings_pages[i].summary,
                                              "lede"));
        break;
    }

    if (content != NULL)
        htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(content));

    htmx_node_add_child(HTMX_NODE(page), HTMX_NODE(pad));

    return HTMX_ELEMENT(g_steal_pointer(&page));
}

/*
 * Renders one settings page.
 *
 * @content is borrowed, not taken: htmx_node_add_child() refs what it is
 * given, so the caller's g_autoptr still owns its own reference and
 * releases it at the end of the scope. Handing this a stolen pointer --
 * which half these call sites did -- leaks the element, because nothing
 * here ever drops that second reference.
 */
static HtmxResponse *
settings_response(ClawtWebApp *app, HtmxRequest *request, const gchar *slug,
                  HtmxElement *content, const gchar *toast, gboolean bad)
{
    g_autoptr(HtmxDiv) wrap = htmx_div_new();
    g_autoptr(HtmxElement) shell = NULL;
    g_autofree gchar *html = NULL;
    const gchar *title = slug;
    guint i;

    /*
     * Copied first, for the same reason page_with_banner() copies: a
     * caller passes clawt_web_app_last_error(), and the content it
     * builds beforehand has already made calls of its own that freed it.
     */
    g_autofree gchar *said = g_strdup(toast);

    if (bad)
        clawt_web_form_refuse(request);

    if (said != NULL) {
        g_autoptr(HtmxDiv) note = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(note), "toast");

        if (bad)
            htmx_element_add_class(HTMX_ELEMENT(note), "notice-bad");

        htmx_node_set_text_content(HTMX_NODE(note), said);
        htmx_node_add_child(HTMX_NODE(wrap), HTMX_NODE(note));
    }

    shell = settings_shell(slug, content);
    htmx_node_add_child(HTMX_NODE(wrap), HTMX_NODE(shell));

    for (i = 0; i < G_N_ELEMENTS(settings_pages); i++) {
        if (g_strcmp0(settings_pages[i].slug, slug) == 0)
            title = settings_pages[i].title;
    }

    html = clawt_web_shell_page(app, title, HTMX_ELEMENT(wrap), request);

    return clawt_web_html_response(html);
}

/* What draws one of these pages, for a handler that draws it twice. */
typedef HtmxElement *(*SettingsContent)(ClawtWebApp *app);

/*
 * The refusal of a save that would replace something changed since the
 * page was drawn, or NULL when it would not.  Asked by every form here
 * about something that already exists, before the first thing is sent.
 */
static HtmxResponse *
settings_stale(ClawtWebApp *app, HtmxRequest *request, const gchar *slug,
               SettingsContent draw)
{
    g_autofree gchar *stale = clawt_web_form_stale(request, draw(app));
    g_autoptr(HtmxElement) content = NULL;

    if (stale == NULL)
        return NULL;

    content = draw(app);

    return settings_response(app, request, slug, content, stale, TRUE);
}

/* A form sent as it was drawn: nothing asked of the daemon. */
static HtmxResponse *
settings_unchanged(ClawtWebApp *app, HtmxRequest *request, const gchar *slug,
                   SettingsContent draw)
{
    g_autoptr(HtmxElement) content = draw(app);

    return settings_response(app, request, slug, content, "Nothing changed.",
                             FALSE);
}

/* ── VM images ───────────────────────────────────────────────────── */

static gchar *
human_size(gint64 bytes)
{
    if (bytes >= 1024LL * 1024 * 1024)
        return g_strdup_printf("%.1f GB", (gdouble)bytes / (1024.0 * 1024 * 1024));
    if (bytes >= 1024 * 1024)
        return g_strdup_printf("%.0f MB", (gdouble)bytes / (1024.0 * 1024));

    return g_strdup_printf("%" G_GINT64_FORMAT " B", bytes);
}

static HtmxElement *
images_content(ClawtWebApp *app)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(JsonNode) cached = clawt_web_app_call(app, "image.vm_list", NULL);
    g_autoptr(JsonNode) catalog = clawt_web_app_call(app, "image.vm_catalog",
                                                     NULL);
    JsonArray *images = clawt_web_member_array(clawt_web_root(cached),
                                               "images");
    JsonArray *sources = clawt_web_member_array(clawt_web_root(catalog),
                                                "sources");
    guint i;

    {
        g_autoptr(HtmxDiv) card = clawt_web_card("On this machine", NULL);
        HtmxElement *body = clawt_web_card_body(card);

        if (images == NULL || json_array_get_length(images) == 0) {
            clawt_web_add(body, clawt_web_empty(
                "No images downloaded",
                "Fetch one below. Until then a VM agent has no disk and "
                "cannot boot."));
        }

        for (i = 0; images != NULL && i < json_array_get_length(images); i++) {
            JsonObject *image = json_array_get_object_element(images, i);
            const gchar *name = clawt_web_member(image, "name", "?");
            gboolean downloading = clawt_web_member_bool(image, "downloading",
                                                         FALSE);
            gint64 got = clawt_web_member_int(image, "bytes", 0);
            gint64 total = clawt_web_member_int(image, "total", 0);
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxDiv) head = htmx_div_new();
            g_autofree gchar *escaped = g_uri_escape_string(name, NULL, FALSE);
            g_autofree gchar *size = human_size(got);

            htmx_element_add_class(HTMX_ELEMENT(row), "list-item");
            htmx_element_add_class(HTMX_ELEMENT(head), "list-item-head");

            {
                g_autoptr(HtmxSpan) label = htmx_span_new();

                htmx_element_add_class(HTMX_ELEMENT(label),
                                       "list-item-title");
                htmx_node_set_text_content(HTMX_NODE(label), name);
                htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(label));
            }

            if (downloading) {
                g_autofree gchar *progress = (total > 0)
                    ? g_strdup_printf("%" G_GINT64_FORMAT "%%",
                                      got * 100 / total)
                    : g_strdup("downloading");

                clawt_web_add(head, clawt_web_badge(progress, "info"));
            } else {
                clawt_web_add(head, clawt_web_badge(size, "neutral"));
            }

            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(head));

            clawt_web_add(row, clawt_web_text(
                clawt_web_member(image, "path", ""), "small muted mono"));

            {
                g_autoptr(HtmxDiv) actions = htmx_div_new();
                g_autofree gchar *action = g_strdup_printf(
                    downloading ? "/settings/images/%s/cancel"
                                : "/settings/images/%s/remove", escaped);

                htmx_element_add_class(HTMX_ELEMENT(actions), "btn-row");
                clawt_web_add(actions, clawt_web_post_button(
                    downloading ? "Cancel" : "Remove", action,
                    downloading ? "default" : "danger",
                    downloading ? NULL
                    /*
                     * Deleting an image an agent's overlay was made from
                     * stops that VM booting, with an error from qemu
                     * about a missing backing file a long way from this
                     * button. The daemon refuses it; the confirmation is
                     * so nobody is surprised by the refusal.
                     */
                    : "Remove this image? An agent whose disk was made "
                      "from it will stop booting."));
                htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(actions));
            }

            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
        }

        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Fetch an image",
            "Cloud images only. An Arch `basic` qcow2 boots perfectly and "
            "admits nobody, because it has no cloud-init -- which is "
            "indistinguishable from a VM that failed to boot.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) form = clawt_web_form("/settings/images/download");
        g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
        g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);

        for (i = 0; sources != NULL && i < json_array_get_length(sources);
             i++) {
            JsonObject *source = json_array_get_object_element(sources, i);
            const gchar *id = clawt_web_member(source, "id", NULL);
            g_autofree gchar *label = NULL;

            if (id == NULL)
                continue;

            label = g_strdup_printf("%s — %s",
                                    clawt_web_member(source, "name", id),
                                    clawt_web_member(source, "note", ""));

            g_ptr_array_add(ids, g_strdup(id));
            g_ptr_array_add(names, g_steal_pointer(&label));
        }

        g_ptr_array_add(ids, NULL);
        g_ptr_array_add(names, NULL);

        clawt_web_add(form, clawt_web_select_field(
            "From the catalog", "name",
            (const gchar *const *)ids->pdata,
            (const gchar *const *)names->pdata, NULL));
        clawt_web_add(form, clawt_web_field(
            "Or a URL", "url", NULL,
            "https://example.org/some-cloud-image.qcow2"));

        {
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) go = clawt_web_button("Download",
                                                        "primary");

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(go));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
        }

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

/* ── Export & import ─────────────────────────────────────────────── */

/*
 * One form, three actions: export to the directory, preview what an
 * import from it would do, and import.  @preview is the last preview's
 * text, shown under the form.
 */
static HtmxElement *
pack_content(const gchar *preview)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(HtmxDiv) card = clawt_web_card("A fleet as a directory",
        "Export writes the agents, teams, routines, triggers, projects, "
        "persona files and skills -- never a secret or this machine's "
        "paths. Import adds what is new and skips what exists unless told; "
        "agents, routines and triggers arrive held, skills disabled. Every "
        "setting that is not known to be harmless and is not what you have "
        "here anyway is listed with its value, and needs to be allowed.");
    HtmxElement *body = clawt_web_card_body(card);
    static const struct {
        const gchar *action;
        const gchar *label;
    } forms[] = {
        { "/settings/pack/export",  "Export" },
        { "/settings/pack/preview", "Preview import" },
        { "/settings/pack/import",  "Import" },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(forms); i++) {
        g_autoptr(HtmxForm) form = clawt_web_form(forms[i].action);
        g_autoptr(HtmxButton) go = clawt_web_button(forms[i].label,
                                                    i == 2 ? "primary"
                                                           : "default");

        clawt_web_add(form, clawt_web_field("Directory", "dir", NULL,
            "absolute path on the daemon's machine"));
        if (i == 2) {
            clawt_web_add(form, clawt_web_field("Resolutions", "resolutions",
                NULL, "agent:scout=rename:scout2, team:crew=replace, "
                      "routine:nightly=skip, project:site=add"));
            clawt_web_add(form, clawt_web_switch_field(
                "Allow the settings the preview lists as needing it",
                "allow_dangerous",
                "Read them first: they are written by whoever made the pack.",
                FALSE));
        }
        htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(go));
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
    }

    if (preview != NULL) {
        g_autoptr(HtmxElement) pre = HTMX_ELEMENT(htmx_pre_new());

        htmx_element_add_class(pre, "console");
        htmx_node_set_text_content(HTMX_NODE(pre), preview);
        clawt_web_add(body, g_steal_pointer(&pre));
    }

    htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

static HtmxResponse *
on_pack_action(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    g_autofree gchar *failure = NULL;
    g_autofree gchar *preview = NULL;
    g_autofree gchar *imported = NULL;
    const gchar *path = htmx_request_get_path(request);
    const gchar *resolutions = clawt_web_form_value(request, "resolutions");

    (void)params;

    clawt_web_payload_set(payload, "dir",
                          clawt_web_form_value(request, "dir") != NULL
                              ? clawt_web_form_value(request, "dir") : "");

    if (g_str_has_suffix(path, "/export")) {
        reply = clawt_web_app_call(app, "fleet.export",
                                   clawt_web_payload_take(
                                       g_steal_pointer(&payload)));
    } else if (g_str_has_suffix(path, "/preview")) {
        reply = clawt_web_app_call(app, "fleet.import_preview",
                                   clawt_web_payload_take(
                                       g_steal_pointer(&payload)));
        if (reply != NULL) {
            JsonObject *root = clawt_web_root(reply);
            JsonArray *items = clawt_web_member_array(root, "items");
            JsonArray *to_fill = clawt_web_member_array(root, "to_fill");
            g_autoptr(GString) text = g_string_new(NULL);
            guint i;

            for (i = 0; items != NULL && i < json_array_get_length(items);
                 i++) {
                JsonObject *item = json_array_get_object_element(items, i);
                g_autofree gchar *line = clawt_fleet_pack_preview_line(item);

                g_string_append_printf(text, "%s\n", line);
            }
            for (i = 0; to_fill != NULL && i < json_array_get_length(to_fill);
                 i++)
                g_string_append_printf(text, "to fill: %s\n",
                    json_array_get_string_element(to_fill, i));
            preview = g_string_free(g_steal_pointer(&text), FALSE);
        }
    } else {
        if (resolutions != NULL && *resolutions != '\0')
            clawt_web_payload_set(payload, "resolutions", resolutions);
        if (clawt_web_form_value(request, "allow_dangerous") != NULL)
            clawt_web_payload_set(payload, "allow_dangerous", "true");
        reply = clawt_web_app_call(app, "fleet.import",
                                   clawt_web_payload_take(
                                       g_steal_pointer(&payload)));
        /* "Done." said nothing of an item that was not taken in. */
        if (reply != NULL && clawt_web_root(reply) != NULL)
            imported = clawt_fleet_pack_import_text(clawt_web_root(reply));
    }

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = pack_content(preview);

    return settings_response(app, request, "pack", content,
        failure != NULL ? failure
                        : (preview != NULL ? "Previewed; nothing changed."
                           : (imported != NULL ? imported : "Done.")),
        failure != NULL);
}

/* ── History ─────────────────────────────────────────────────────── */

/*
 * Every kept version, newest first; one of them opened (@open, a
 * revision id) shows its diff against now and a Restore form above the
 * list.
 */
static HtmxElement *
history_content(ClawtWebApp *app, const gchar *open)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *revisions;
    guint i;

    if (open != NULL) {
        g_autoptr(ClawtWebPayload) ask = clawt_web_payload_new();
        g_autoptr(JsonNode) diff = NULL;
        g_autofree gchar *title = g_strdup_printf("Revision %s against now",
                                                  open);
        g_autoptr(HtmxDiv) card = clawt_web_card(title, NULL);
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxElement) pre = HTMX_ELEMENT(htmx_pre_new());
        g_autofree gchar *action = g_strdup_printf(
            "/settings/history/%s/restore", open);

        clawt_web_payload_set(ask, "from", open);
        diff = clawt_web_app_call(app, "revision.diff",
                                  clawt_web_payload_take(
                                      g_steal_pointer(&ask)));

        htmx_element_add_class(pre, "console");
        htmx_node_set_text_content(HTMX_NODE(pre),
            diff == NULL ? clawt_web_app_last_error(app)
                         : (*clawt_web_member(clawt_web_root(diff), "diff",
                                              "") != '\0'
                                ? clawt_web_member(clawt_web_root(diff),
                                                   "diff", "")
                                : "This version is how it reads now."));
        clawt_web_add(body, g_steal_pointer(&pre));
        clawt_web_add(body, clawt_web_post_button("Restore this version",
            action, "primary",
            "Put this version back? It becomes the newest version; nothing "
            "is lost."));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    clawt_web_payload_set(payload, "limit", "100");
    reply = clawt_web_app_call(app, "revision.list",
                               clawt_web_payload_take(g_steal_pointer(&payload)));
    revisions = clawt_web_member_array(clawt_web_root(reply), "revisions");

    if (revisions == NULL || json_array_get_length(revisions) == 0)
        clawt_web_add(box, clawt_web_empty("No versions kept yet",
            "The config, each persona file and each skill are kept every "
            "time they change."));

    for (i = 0; revisions != NULL && i < json_array_get_length(revisions);
         i++) {
        JsonObject *revision = json_array_get_object_element(revisions, i);
        gint64 id = json_object_get_int_member(revision, "id");
        g_autoptr(GDateTime) at = g_date_time_new_from_unix_local(
            json_object_get_int_member(revision, "at"));
        g_autofree gchar *when = g_date_time_format(at, "%F %R");
        g_autofree gchar *href = g_strdup_printf("/settings/history/%"
                                                 G_GINT64_FORMAT, id);
        g_autofree gchar *label = g_strdup_printf(
            "%s %s -- %s, by %s%s%s",
            clawt_web_member(revision, "kind", ""),
            clawt_web_member(revision, "subject", ""), when,
            clawt_web_member(revision, "author", "clawtilla"),
            clawt_web_member(revision, "note", NULL) != NULL ? " -- " : "",
            clawt_web_member(revision, "note", ""));
        g_autoptr(HtmxDiv) row = htmx_div_new();
        HtmxA *link = htmx_a_new_with_href(href);

        htmx_node_set_text_content(HTMX_NODE(link), label);
        clawt_web_add(row, link);
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(row));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

static HtmxResponse *
on_history_open(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *id = clawt_web_param(params, "revision");
    g_autoptr(HtmxElement) content = history_content(app, id);

    return settings_response(app, request, "history", content, NULL, FALSE);
}

static HtmxResponse *
on_history_restore(HtmxRequest *request, GHashTable *params,
                   gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *id = clawt_web_param(params, "revision");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *failure = NULL;
    g_autoptr(HtmxElement) content = NULL;

    clawt_web_payload_set(payload, "id", id);
    reply = clawt_web_app_call(app, "revision.restore",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = history_content(app, NULL);

    return settings_response(app, request, "history", content,
                             failure != NULL ? failure
                                             : "Restored; it is the newest "
                                               "version now.",
                             failure != NULL);
}

/* ── Projects ────────────────────────────────────────────────────── */

/* The text fields a project's card edits, by key, label and hint. */
static const struct {
    const gchar *key;
    const gchar *label;
    const gchar *hint;
} project_fields[] = {
    { "name",                "Name",       NULL },
    { "goal",                "Goal",       "Every assignment in it starts with this" },
    { "directory",           "Directory",  "Absolute host path of its repository" },
    { "review_by",           "Reviewed by", NULL },
    { "agents",              "Agents",     "Comma-separated; empty for every agent" },
    { "monthly_budget_usd",  "Monthly budget (USD)", "0 for none" },
    { "budget_warn_percent", "Warn at percent", "80" },
};

static gchar *
project_field_text(JsonObject *project, const gchar *key)
{
    JsonNode *node;

    if (!json_object_has_member(project, key))
        return g_strdup("");

    node = json_object_get_member(project, key);

    if (JSON_NODE_HOLDS_ARRAY(node)) {
        JsonArray *items = json_node_get_array(node);
        g_autoptr(GString) out = g_string_new(NULL);
        guint i;

        for (i = 0; i < json_array_get_length(items); i++)
            g_string_append_printf(out, "%s%s", i > 0 ? ", " : "",
                                   json_array_get_string_element(items, i));
        return g_string_free(g_steal_pointer(&out), FALSE);
    }

    if (json_node_get_value_type(node) == G_TYPE_DOUBLE)
        return clawt_number_to_text(json_node_get_double(node));
    if (json_node_get_value_type(node) == G_TYPE_INT64)
        return g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));
    if (json_node_get_value_type(node) == G_TYPE_STRING)
        return g_strdup(json_node_get_string(node));

    return g_strdup("");
}

static HtmxElement *
projects_content(ClawtWebApp *app)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "project.list", NULL);
    JsonArray *projects = clawt_web_member_array(clawt_web_root(reply),
                                                 "projects");
    guint i;

    if (projects == NULL || json_array_get_length(projects) == 0)
        clawt_web_add(box, clawt_web_empty(
            "No projects",
            "A fleet works without them. A project tells each piece of work "
            "what it is for, and keeps a monthly budget on it."));

    for (i = 0; projects != NULL && i < json_array_get_length(projects); i++) {
        JsonObject *project = json_array_get_object_element(projects, i);
        const gchar *id = clawt_web_member(project, "id", "?");
        g_autofree gchar *escaped = g_uri_escape_string(id, NULL, FALSE);
        g_autofree gchar *action = g_strdup_printf(
            "/settings/projects/%s/save", escaped);
        g_autofree gchar *remove = g_strdup_printf(
            "/settings/projects/%s/remove", escaped);
        g_autofree gchar *confirm = g_strdup_printf(
            "Remove the project %s? Its tasks keep its name.", id);
        gdouble budget = json_object_get_double_member_with_default(
            project, "monthly_budget_usd", 0);
        gdouble spent = json_object_get_double_member_with_default(
            project, "month_spend_usd", 0);
        g_autofree gchar *money = (budget > 0)
            ? g_strdup_printf("$%.2f of $%.2f this month%s", spent, budget,
                              json_object_get_boolean_member_with_default(
                                  project, "stopped", FALSE)
                                  ? " · stopped" : "")
            : g_strdup_printf("$%.2f this month · no budget", spent);
        g_autoptr(HtmxDiv) card = clawt_web_card(
            clawt_web_member(project, "name", id), money);
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) form = clawt_web_form(action);
        guint f;

        for (f = 0; f < G_N_ELEMENTS(project_fields); f++) {
            g_autofree gchar *value = project_field_text(
                project, project_fields[f].key);

            /*
             * Who reviews is a fixed list plus the agents (0.51.3), not a
             * word to remember the spelling of.
             */
            if (g_strcmp0(project_fields[f].key, "review_by") == 0) {
                g_autoptr(JsonNode) listed = clawt_web_app_call(
                    app, "agent.list", NULL);
                JsonArray *agents = clawt_web_member_array(
                    clawt_web_root(listed), "agents");
                g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
                g_auto(GStrv) agent_ids = NULL;
                guint a;

                for (a = 0; agents != NULL &&
                            a < json_array_get_length(agents); a++)
                    g_strv_builder_add(ids, clawt_web_member(
                        json_array_get_object_element(agents, a), "id",
                        ""));
                agent_ids = g_strv_builder_end(ids);
                clawt_web_add(form, clawt_web_review_by_field(
                    "review_by", (const gchar *const *)agent_ids, TRUE,
                    value));
                continue;
            }

            /* Paragraphs, usually: a line of its own would join them. */
            if (g_strcmp0(project_fields[f].key, "goal") == 0) {
                clawt_web_add(form, clawt_web_textarea_field(
                    project_fields[f].label, project_fields[f].key, value,
                    3));
                clawt_web_add(form, clawt_web_text(project_fields[f].hint,
                                                   "small muted"));
                continue;
            }

            clawt_web_add(form, clawt_web_field(project_fields[f].label,
                                                project_fields[f].key, value,
                                                project_fields[f].hint));
        }

        clawt_web_add(form, clawt_web_switch_field(
            "Stop at the budget", "budget_hard_stop",
            "Refuse new work in it once the month's budget is spent",
            json_object_get_boolean_member_with_default(
                project, "budget_hard_stop", FALSE)));

        {
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) save = clawt_web_button("Save", "primary");

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(save), "type", "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(save));
            clawt_web_add(row, clawt_web_post_button("Remove", remove,
                                                     "danger", confirm));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
        }

        clawt_web_form_track(form);
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        g_autoptr(HtmxDiv) card = clawt_web_card("New project", NULL);
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) form = clawt_web_form("/settings/projects/add");
        g_autoptr(HtmxDiv) row = htmx_div_new();
        g_autoptr(HtmxButton) add = clawt_web_button("Create", "primary");

        clawt_web_add(form, clawt_web_field("Id", "project", NULL, "website"));
        clawt_web_add(form, clawt_web_textarea_field("Goal", "goal", NULL,
                                                     3));
        clawt_web_add(form, clawt_web_field("Directory", "directory", NULL,
                                            "/home/you/src/website"));
        htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
        htmx_element_set_attribute(HTMX_ELEMENT(add), "type", "submit");
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(add));
        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

static HtmxResponse *
on_project_add(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    static const gchar *const keys[] = { "project", "goal", "directory" };
    guint i;

    (void)params;

    for (i = 0; i < G_N_ELEMENTS(keys); i++) {
        const gchar *value = clawt_web_form_value(request, keys[i]);

        if (value != NULL && *value != '\0')
            clawt_web_payload_set(payload, keys[i], value);
    }

    reply = clawt_web_app_call(app, "project.create",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL) {
        g_autofree gchar *failure = g_strdup(clawt_web_app_last_error(app));
        g_autoptr(HtmxElement) content = projects_content(app);

        return settings_response(app, request, "projects", content, failure,
                                 TRUE);
    }

    {
        g_autoptr(HtmxElement) content = projects_content(app);

        return settings_response(app, request, "projects", content,
                                 "Project created.", FALSE);
    }
}

static HtmxResponse *
on_project_save(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *id = clawt_web_param(params, "project");
    g_autoptr(HtmxElement) content = NULL;
    g_autoptr(GPtrArray) saved = g_ptr_array_new();
    HtmxResponse *stale = settings_stale(app, request, "projects",
                                         projects_content);
    guint i;

    if (stale != NULL)
        return stale;

    /* Every field that was changed, then the switch. */
    for (i = 0; i <= G_N_ELEMENTS(project_fields); i++) {
        const gchar *key = (i < G_N_ELEMENTS(project_fields))
            ? project_fields[i].key : "budget_hard_stop";
        const gchar *value = clawt_web_form_value(request, key);
        g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
        g_autoptr(JsonNode) reply = NULL;

        if (i == G_N_ELEMENTS(project_fields))
            value = !clawt_web_form_had(request, key) ? NULL
                    : clawt_web_form_flag(request, key) ? "true" : "false";

        if (value == NULL)
            continue;

        clawt_web_payload_set(payload, "project", id);
        clawt_web_payload_set(payload, "key", key);
        clawt_web_payload_set(payload, "value", value);
        reply = clawt_web_app_call(app, "project.set",
                                   clawt_web_payload_take(
                                       g_steal_pointer(&payload)));

        if (reply == NULL) {
            g_autofree gchar *failure = clawt_web_partly_saved(
                clawt_web_app_last_error(app), saved);

            content = projects_content(app);
            return settings_response(app, request, "projects", content,
                                     failure, TRUE);
        }

        g_ptr_array_add(saved, (gpointer)(i < G_N_ELEMENTS(project_fields)
            ? project_fields[i].label : "Stop at the budget"));
    }

    if (saved->len == 0)
        return settings_unchanged(app, request, "projects", projects_content);

    content = projects_content(app);

    return settings_response(app, request, "projects", content, "Saved.",
                             FALSE);
}

/* ── Teams ───────────────────────────────────────────────────────── */

static HtmxElement *
teams_content(ClawtWebApp *app)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "team.list", NULL);
    JsonArray *teams = clawt_web_member_array(clawt_web_root(reply), "teams");
    guint i;

    /*
     * Fleet-level mistakes -- two leads on one team, an agent naming a
     * team nobody declared -- are warnings rather than errors, because a
     * fleet is edited by hand and half-built states are ordinary. The
     * symptom otherwise is work quietly going nowhere.
     */
    clawt_web_warnings(HTMX_ELEMENT(box), reply);

    if (teams == NULL || json_array_get_length(teams) == 0)
        clawt_web_add(box, clawt_web_empty(
            "No teams",
            "Without one, only the chief of staff can hand work out."));

    for (i = 0; teams != NULL && i < json_array_get_length(teams); i++) {
        JsonObject *team = json_array_get_object_element(teams, i);
        const gchar *id = clawt_web_member(team, "id", "?");
        g_autofree gchar *escaped = g_uri_escape_string(id, NULL, FALSE);
        g_autofree gchar *action = g_strdup_printf("/settings/teams/%s/save",
                                                   escaped);
        g_autofree gchar *remove = g_strdup_printf("/settings/teams/%s/remove",
                                                   escaped);
        g_autofree gchar *members = NULL;
        g_autoptr(HtmxDiv) card = NULL;
        HtmxElement *body;
        g_autoptr(HtmxForm) form = NULL;
        JsonArray *member_array = clawt_web_member_array(team, "members");
        g_autoptr(GString) joined = g_string_new(NULL);
        guint m;

        for (m = 0; member_array != NULL &&
                    m < json_array_get_length(member_array); m++)
            g_string_append_printf(joined, "%s%s", m > 0 ? ", " : "",
                                   json_array_get_string_element(member_array,
                                                                 m));

        /* other fleets' agents, with fleet and presence (VENTURE #232) */
        {
            g_autofree gchar *remote = clawt_team_remote_members_label(team);

            members = g_strdup_printf(
                "%" G_GINT64_FORMAT " of %" G_GINT64_FORMAT " running · %s%s%s",
                clawt_web_member_int(team, "running", 0),
                clawt_web_member_int(team, "total", 0),
                joined->len > 0 ? joined->str : "no members",
                *remote != '\0' ? " · other fleets: " : "", remote);
        }

        card = clawt_web_card(clawt_web_member(team, "name", id), members);
        body = clawt_web_card_body(card);
        form = clawt_web_form(action);

        clawt_web_add(form, clawt_web_field(
            "Name", "name", clawt_web_member(team, "name", ""), NULL));
        clawt_web_add(form, clawt_web_textarea_field(
            "Description", "description",
            clawt_web_member(team, "description", ""), 2));
        clawt_web_add(form, clawt_web_text(
            "What this team is for. The agents read it.", "small muted"));
        clawt_web_add(form, clawt_web_field(
            "Colour", "color", clawt_web_member(team, "color", ""), NULL));
        /* comma separated; the daemon splits and checks (docs/team-tags.org) */
        {
            g_autofree gchar *tags = clawt_team_tags_label(team);

            clawt_web_add(form, clawt_web_field("Tags", "tags", tags,
                                                "ephemeral, acme:night-shift"));
        }

        {
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) save = clawt_web_button("Save", "primary");
            g_autofree gchar *confirm = g_strdup_printf(
                "Remove the team %s? Its agents stay, without a team.", id);

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(save), "type", "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(save));
            clawt_web_add(row, clawt_web_post_button("Remove", remove,
                                                     "danger", confirm));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
        }

        clawt_web_form_track(form);
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        g_autoptr(HtmxDiv) card = clawt_web_card("New team", NULL);
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) form = clawt_web_form("/settings/teams/add");

        clawt_web_add(form, clawt_web_field("Id", "id", NULL, "research"));
        clawt_web_add(form, clawt_web_field("Name", "name", NULL,
                                            "Research"));

        {
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) add = clawt_web_button("Create", "primary");

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(add), "type", "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(add));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
        }

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

/* ── Spending ────────────────────────────────────────────────────── */

/*
 * The period and grouping a request asked for, as indices into the
 * library's own tables.  An index rather than a slug of our own, so
 * there is no second list here to fall out of step with the GTK and
 * libregnum pages; anything unreadable is the first of each.
 */
static guint
spending_period_index(
	HtmxRequest *request
){
	const gchar *word = htmx_request_get_query_param(request, "period");
	guint64 index = 0;

	if (word == NULL || !g_ascii_string_to_unsigned(word, 10, 0,
			clawt_usage_period_count() - 1, &index, NULL))
		return 0;

	return (guint)index;
}

static const gchar *
spending_group_nick(
	HtmxRequest *request
){
	const gchar *word = htmx_request_get_query_param(request, "by");
	gint index = clawt_usage_group_index(word);

	return clawt_usage_group_nth(index >= 0 ? (guint)index : 0);
}

/* One request for both the page and the download, so they cannot differ. */
static JsonNode *
spending_ledger(
	ClawtWebApp *app,
	guint        period,
	const gchar *by
){
	return clawt_web_app_call(app, "usage.ledger",
		clawt_usage_ledger_payload(
			clawt_usage_period_since(period,
						 g_get_real_time() / G_USEC_PER_SEC),
			by, NULL));
}

/* A row of links, one per choice, the current one marked. */
static HtmxElement *
spending_tabs(
	const gchar *label,
	guint        count,
	guint        current,
	gboolean     periods,
	guint        period,
	const gchar *by
){
	g_autoptr(HtmxElement) nav = HTMX_ELEMENT(htmx_nav_new());
	guint i;

	htmx_element_add_class(nav, "tabs");
	htmx_element_set_attribute(nav, "aria-label", label);

	for (i = 0; i < count; i++) {
		g_autofree gchar *url = periods
			? g_strdup_printf("/settings/spending?period=%u&by=%s", i, by)
			: g_strdup_printf("/settings/spending?period=%u&by=%s", period,
					  clawt_usage_group_nth(i));
		g_autoptr(HtmxA) tab = htmx_a_new_with_href(url);

		htmx_element_add_class(HTMX_ELEMENT(tab), "tab");
		htmx_node_set_text_content(HTMX_NODE(tab),
			periods ? clawt_usage_period_label(i) : clawt_usage_group_label(i));

		if (i == current)
			htmx_element_set_attribute(HTMX_ELEMENT(tab), "aria-current",
						   "page");

		htmx_node_add_child(HTMX_NODE(nav), HTMX_NODE(tab));
	}

	return HTMX_ELEMENT(g_steal_pointer(&nav));
}

static void
spending_cells(
	HtmxTr     *tr,
	JsonObject *group
){
	g_autofree gchar *turns = g_strdup_printf(
		"%" G_GINT64_FORMAT, clawt_web_member_int(group, "turns", 0));
	g_autofree gchar *unpriced = g_strdup_printf(
		"%" G_GINT64_FORMAT, clawt_web_member_int(group, "unpriced_turns", 0));
	g_autofree gchar *in = g_strdup_printf(
		"%" G_GINT64_FORMAT, clawt_web_member_int(group, "input_tokens", 0));
	g_autofree gchar *out = g_strdup_printf(
		"%" G_GINT64_FORMAT, clawt_web_member_int(group, "output_tokens", 0));
	g_autofree gchar *cost = clawt_usage_ledger_cost_label(group);
	const gchar *values[5];
	guint c;

	values[0] = turns;
	values[1] = unpriced;
	values[2] = in;
	values[3] = out;
	values[4] = cost;

	for (c = 0; c < G_N_ELEMENTS(values); c++) {
		g_autoptr(HtmxTd) td = htmx_td_new_with_text(values[c]);

		htmx_element_add_class(HTMX_ELEMENT(td), "num");
		htmx_node_add_child(HTMX_NODE(tr), HTMX_NODE(td));
	}
}

static HtmxElement *
spending_content(
	ClawtWebApp *app,
	HtmxRequest *request
){
	g_autoptr(HtmxDiv) box = htmx_div_new();
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *unpriced = NULL;
	JsonObject *root;
	JsonArray *groups;
	JsonObject *total;
	g_autoptr(HtmxElement) wrap = HTMX_ELEMENT(htmx_div_new());
	g_autoptr(HtmxTable) table = htmx_table_new();
	g_autoptr(HtmxThead) head = htmx_thead_new();
	g_autoptr(HtmxTbody) rows = htmx_tbody_new();
	g_autoptr(HtmxTfoot) foot = htmx_tfoot_new();
	guint period = spending_period_index(request);
	const gchar *by = spending_group_nick(request);
	guint i;

	/* clawt_web_add() takes the reference spending_tabs() hands back */
	clawt_web_add(box, spending_tabs("Period", clawt_usage_period_count(),
					 period, TRUE, period, by));
	clawt_web_add(box, spending_tabs("Group by", clawt_usage_group_count(),
					 (guint)MAX(clawt_usage_group_index(by), 0),
					 FALSE, period, by));

	reply = spending_ledger(app, period, by);
	root = clawt_web_root(reply);
	groups = clawt_web_member_array(root, "groups");
	total = clawt_web_member_object(root, "total");

	if (g_strcmp0(by, "tag") == 0 && root != NULL) {
		g_autofree gchar *chart = clawt_usage_ledger_chart(root);
		g_autoptr(HtmxElement) pre = HTMX_ELEMENT(htmx_pre_new());

		/*
		 * A paragraph collapses the chart's lines.  The bars and
		 * the UpSet are text, so they go in a pre, escaped.
		 */
		htmx_element_add_class(pre, "console");
		htmx_node_set_text_content(HTMX_NODE(pre),
					   chart != NULL ? chart : "");
		clawt_web_add(box, g_steal_pointer(&pre));
	}

	{
		g_autoptr(HtmxTr) tr = htmx_tr_new();

		clawt_web_add(tr, htmx_th_new_with_text(clawt_usage_group_label(
			(guint)MAX(clawt_usage_group_index(by), 0))));
		clawt_web_add(tr, htmx_th_new_with_text("Turns"));
		clawt_web_add(tr, htmx_th_new_with_text("Unpriced"));
		clawt_web_add(tr, htmx_th_new_with_text("In"));
		clawt_web_add(tr, htmx_th_new_with_text("Out"));
		clawt_web_add(tr, htmx_th_new_with_text("Cost"));
		htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(tr));
	}

	for (i = 0; groups != NULL && i < json_array_get_length(groups); i++) {
		JsonObject *group = json_array_get_object_element(groups, i);
		g_autoptr(HtmxTr) tr = htmx_tr_new();

		clawt_web_add(tr, htmx_td_new_with_text(
			clawt_web_member(group, "key", "?")));
		spending_cells(tr, group);
		htmx_node_add_child(HTMX_NODE(rows), HTMX_NODE(tr));
	}

	{
		g_autoptr(HtmxTr) tr = htmx_tr_new();

		clawt_web_add(tr, htmx_td_new_with_text("Fleet"));
		spending_cells(tr, total);
		htmx_node_add_child(HTMX_NODE(foot), HTMX_NODE(tr));
	}

	htmx_node_add_child(HTMX_NODE(table), HTMX_NODE(head));
	htmx_node_add_child(HTMX_NODE(table), HTMX_NODE(rows));
	htmx_node_add_child(HTMX_NODE(table), HTMX_NODE(foot));

	htmx_element_add_class(wrap, "table-wrap");
	htmx_node_add_child(HTMX_NODE(wrap), HTMX_NODE(table));
	htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(wrap));

	/* the turns a total quietly leaves out, said where nobody misses it */
	unpriced = clawt_usage_ledger_notes(root);
	if (unpriced != NULL) {
		g_autoptr(HtmxDiv) notice = htmx_div_new();

		htmx_element_add_class(HTMX_ELEMENT(notice), "notice");
		htmx_element_add_class(HTMX_ELEMENT(notice), "spending-unpriced");
		clawt_web_add(notice, clawt_web_text(unpriced, NULL));
		htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(notice));
	}

	{
		g_autoptr(HtmxDiv) row = htmx_div_new();
		g_autofree gchar *url = g_strdup_printf(
			"/settings/spending/export?period=%u&by=%s", period, by);
		g_autofree gchar *name = clawt_usage_ledger_csv_name(
			root, g_get_real_time() / G_USEC_PER_SEC);
		g_autoptr(HtmxA) download = htmx_a_new_with_href(url);

		htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
		htmx_element_add_class(HTMX_ELEMENT(download), "btn");
		htmx_element_add_class(HTMX_ELEMENT(download), "spending-export");
		htmx_element_set_attribute(HTMX_ELEMENT(download), "download", name);
		htmx_element_set_attribute(HTMX_ELEMENT(download), "title",
			"The table above as a spreadsheet-safe CSV file");
		htmx_node_set_text_content(HTMX_NODE(download), "Export CSV");
		htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(download));
		htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(row));
	}

	/*
	 * Said here, because somebody reconciling these against an invoice
	 * should not have to work it out: IN counts *new* input tokens, and a
	 * CLI backend bills cache reads and writes that never appear in it.
	 * The cost column is the provider's own figure.
	 */
	clawt_web_add(box, clawt_web_text(
		"Cost is the figure the provider reported for each turn, not an "
		"estimate. IN counts only new input tokens -- cached context is "
		"billed and is not reported as tokens, so a turn can honestly "
		"show eight input tokens against a bill of two cents. Origin "
		"says what started the work: you, another agent, a routine or a "
		"trigger. Unpriced turns have no recorded price and are not in "
		"the cost -- unknown, not free.",
		"small muted"));

	return HTMX_ELEMENT(g_steal_pointer(&box));
}

/*
 * The same table as a file the browser saves.
 *
 * Content-Disposition rather than a path on disk: the machine running
 * clawtilla-web is not necessarily the one looking at it.  The CSV is
 * the library's, so it is byte for byte what `clawtilla cost --csv`
 * and the other clients write.
 */
static HtmxResponse *
on_spending_export(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	ClawtWebApp *app = user_data;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *csv = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *disposition = NULL;
	JsonObject *root;
	HtmxResponse *response;

	(void)params;

	reply = spending_ledger(app, spending_period_index(request),
				spending_group_nick(request));
	root = clawt_web_root(reply);

	if (root == NULL) {
		/* settings_response() borrows the content; this scope owns it */
		g_autoptr(HtmxElement) content = spending_content(app, request);

		return settings_response(app, request, "spending", content,
					 "The daemon did not answer; nothing was exported.",
					 TRUE);
	}

	csv = clawt_usage_ledger_csv(root);
	name = clawt_usage_ledger_csv_name(root, g_get_real_time() / G_USEC_PER_SEC);
	disposition = g_strdup_printf("attachment; filename=\"%s\"", name);

	response = htmx_response_new_with_content(csv);
	htmx_response_set_content_type(response, "text/csv; charset=utf-8");
	htmx_response_add_header(response, "Content-Disposition", disposition);

	return response;
}

/* ── Integrations ────────────────────────────────────────────────── */

static HtmxElement *
integrations_content(ClawtWebApp *app)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "integration.list",
                                                   NULL);
    g_autoptr(JsonNode) types = clawt_web_app_call(app, "integration.types",
                                                   NULL);
    JsonArray *list = clawt_web_member_array(clawt_web_root(reply),
                                             "integrations");
    JsonArray *type_list = clawt_web_member_array(clawt_web_root(types),
                                                  "types");
    guint i;

    /*
     * A shared account is a fleet-level bug no single agent can see: two
     * agents on one Matrix login receive each other's messages and answer
     * as the same person, which reads as the fleet misbehaving.
     */
    clawt_web_warnings(HTMX_ELEMENT(box), reply);

    if (list == NULL || json_array_get_length(list) == 0)
        clawt_web_add(box, clawt_web_empty("No integrations", NULL));

    for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
        JsonObject *integration = json_array_get_object_element(list, i);
        const gchar *name = clawt_web_member(integration, "name", "?");
        const gchar *type = clawt_web_member(integration, "type", "?");
        g_autofree gchar *escaped = g_uri_escape_string(name, NULL, FALSE);
        g_autoptr(HtmxDiv) card = clawt_web_card(name, type);
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxDiv) row = htmx_div_new();
        g_autofree gchar *health = g_strdup_printf(
            "/settings/integrations/%s/health", escaped);
        g_autofree gchar *test = g_strdup_printf(
            "/settings/integrations/%s/test", escaped);
        g_autofree gchar *remove = g_strdup_printf(
            "/settings/integrations/%s/remove", escaped);

        clawt_web_add(body, clawt_web_row(
            "Scope", clawt_web_member(integration, "scope", "—")));
        clawt_web_add(body, clawt_web_row(
            "Enabled", clawt_web_member_bool(integration, "enabled", TRUE)
                       ? "yes" : "no"));

        htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
        clawt_web_add(row, clawt_web_post_button("Check health", health,
                                                 "default", NULL));

        /*
         * A notifier is correct precisely when nothing happens, which
         * makes it the one thing you cannot tell is working by looking
         * at it. The test ignores both the event list and the quiet
         * hours on purpose.
         */
        if (g_strcmp0(type, "notify") == 0)
            clawt_web_add(row, clawt_web_post_button("Send a test", test,
                                                     "default", NULL));

        clawt_web_add(row, clawt_web_post_button(
            "Remove", remove, "danger", "Remove this integration?"));
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        g_autoptr(HtmxDiv) card = clawt_web_card("Add one", NULL);
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) form = clawt_web_form("/settings/integrations/add");
        g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
        g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);

        for (i = 0; type_list != NULL && i < json_array_get_length(type_list);
             i++) {
            JsonObject *type = json_array_get_object_element(type_list, i);
            const gchar *id = clawt_web_member(type, "id", NULL);

            if (id == NULL)
                continue;

            g_ptr_array_add(ids, g_strdup(id));

            /*
             * The name a person would say, then what it is for.  This
             * read "mcp — Give agents the tools of any MCP server":
             * a lowercase config value in front of the sentence that
             * explains it.
             */
            g_ptr_array_add(labels, g_strdup_printf(
                "%s — %s", clawt_integration_type_label(id),
                clawt_web_member(type, "summary", "")));
        }

        g_ptr_array_add(ids, NULL);
        g_ptr_array_add(labels, NULL);

        clawt_web_add(form, clawt_web_field(
            "Name", "name", NULL, "work-matrix"));
        clawt_web_add(form, clawt_web_text(
            "How you refer to it later. For an MCP server it is also the "
            "key it gets in every agent's .mcp.json.", "small muted"));
        clawt_web_add(form, clawt_web_select_field(
            "What it is", "type", (const gchar *const *)ids->pdata,
            (const gchar *const *)labels->pdata, NULL));

        /*
         * What each one will ask for, before it is chosen.
         *
         * A select shows one option at a time, so the summary beside a
         * type is only visible while the list is open -- and what it
         * *needs* was not said anywhere until the editor was already
         * open.
         */
        for (i = 0; type_list != NULL && i < json_array_get_length(type_list);
             i++) {
            JsonObject *type = json_array_get_object_element(type_list, i);
            const gchar *id = clawt_web_member(type, "id", NULL);
            g_autofree gchar *needs = NULL;
            g_autofree gchar *line = NULL;

            if (id == NULL)
                continue;

            needs = clawt_integration_needs_summary(id);

            if (needs == NULL)
                continue;

            line = g_strdup_printf("%s: %s",
                                   clawt_integration_type_label(id), needs);
            clawt_web_add(form, clawt_web_text(line, "small muted"));
        }

        {
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) add = clawt_web_button("Add", "primary");

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(add), "type", "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(add));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
        }

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

/* ── Connectors ──────────────────────────────────────────────────── */

/*
 * "Present as a directory: Auto / Always / Never", walked from the
 * library's enumeration so a mode added there is offered here at once.
 */
static HtmxElement *
directory_form(const gchar *escaped, const gchar *current)
{
    g_autofree gchar *action = g_strdup_printf(
        "/settings/connectors/%s/directory", escaped);
    g_autoptr(HtmxForm) form = clawt_web_form(action);
    g_autoptr(GPtrArray) nicks = g_ptr_array_new();
    g_autoptr(GPtrArray) labels = g_ptr_array_new();
    guint i;

    for (i = 0; i < clawt_tool_directory_mode_count(); i++) {
        g_ptr_array_add(nicks,
                        (gpointer)clawt_tool_directory_mode_nth_nick(i));
        g_ptr_array_add(labels,
                        (gpointer)clawt_tool_directory_mode_nth_label(i));
    }

    g_ptr_array_add(nicks, NULL);
    g_ptr_array_add(labels, NULL);

    clawt_web_add(form, clawt_web_select_field(
        "Present as a directory", "directory",
        (const gchar *const *)nicks->pdata,
        (const gchar *const *)labels->pdata, current));

    {
        g_autoptr(HtmxDiv) buttons = htmx_div_new();
        g_autoptr(HtmxButton) save = clawt_web_button("Save", "default");

        htmx_element_add_class(HTMX_ELEMENT(buttons), "btn-row");
        htmx_element_set_attribute(HTMX_ELEMENT(save), "type", "submit");
        htmx_node_add_child(HTMX_NODE(buttons), HTMX_NODE(save));
        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(buttons));
    }

    clawt_web_form_track(form);

    return HTMX_ELEMENT(g_steal_pointer(&form));
}

/*
 * The integration broker's card: which broker and the library's word for
 * its state, what it is doing, its dashboard, and the lifecycle buttons
 * that can do something now.  First on the page, because its connectors
 * are in the list below it.
 */
/*
 * The fleet's Stalwart and every agent's inboxes, from mailserver.status
 * and inbox.list -- memory and config, never a mail call -- so the page
 * renders at once on a tailnet with no route out.
 */
static void
add_mail_card(ClawtWebApp *app, HtmxDiv *box)
{
    g_autoptr(JsonNode) status_reply = clawt_web_app_call(app, "mailserver.status",
                                                          NULL);
    g_autoptr(JsonNode) inbox_reply = clawt_web_app_call(app, "inbox.list", NULL);
    JsonObject *status = clawt_web_root(status_reply);
    JsonObject *listing = clawt_web_root(inbox_reply);
    JsonArray *inboxes = listing != NULL &&
                         json_object_has_member(listing, "inboxes")
                         ? json_object_get_array_member(listing, "inboxes") : NULL;
    const gchar *mode = clawt_web_member(status, "mode", "off");
    const gchar *nick = clawt_web_member(status, "state", NULL);
    gboolean managed = g_strcmp0(mode, "managed") == 0;
    gint state = (gint)CLAWT_BROKER_STATE_DISABLED;
    g_autofree gchar *title = NULL;
    g_autoptr(HtmxDiv) card = NULL;
    g_autoptr(HtmxDiv) buttons = htmx_div_new();
    HtmxElement *body;
    guint i;

    if (status == NULL)
        return;

    if (managed && nick != NULL)
        clawt_enum_from_nick(CLAWT_TYPE_BROKER_STATE, nick, &state);

    title = g_strdup_printf("Stalwart (%s) — %s", mode,
                            managed
                            ? clawt_broker_state_label((ClawtBrokerState)state)
                            : clawt_web_member(status, "label", "Off"));
    card = clawt_web_card(title, "Agent email");
    body = clawt_web_card_body(card);

    if (g_strcmp0(mode, "off") == 0)
        clawt_web_add(body, clawt_web_row(
            "Mail server", "off; set mailserver.mode to managed (clawtilla runs "
                           "Stalwart in podman) or external, for stalwart inboxes"));
    else {
        if (clawt_web_member(status, "detail", NULL) != NULL)
            clawt_web_add(body, clawt_web_row("Now",
                                              clawt_web_member(status, "detail", "")));
        if (clawt_web_member(status, "note", NULL) != NULL)
            clawt_web_add(body, clawt_web_row("Note",
                                              clawt_web_member(status, "note", "")));
        clawt_web_add(body, clawt_web_row("JMAP", clawt_web_member(status, "url", "?")));
        clawt_web_add(body, clawt_web_row("Domain",
            *clawt_web_member(status, "domain", "") != '\0'
            ? clawt_web_member(status, "domain", "") : "not set"));
    }

    htmx_element_add_class(HTMX_ELEMENT(buttons), "btn-row");
    if (managed && (state == CLAWT_BROKER_STATE_STOPPED ||
                    state == CLAWT_BROKER_STATE_ERROR))
        clawt_web_add(buttons, clawt_web_post_button(
            "Start", "/settings/connectors/mailserver/start", "primary", NULL));
    if (managed && (state == CLAWT_BROKER_STATE_STARTING ||
                    state == CLAWT_BROKER_STATE_RUNNING ||
                    state == CLAWT_BROKER_STATE_ERROR))
        clawt_web_add(buttons, clawt_web_post_button(
            "Stop", "/settings/connectors/mailserver/stop", "default",
            "Stop the fleet's mail server? Its mail stays."));
    if (managed && (state == CLAWT_BROKER_STATE_RUNNING ||
                    state == CLAWT_BROKER_STATE_ERROR))
        clawt_web_add(buttons, clawt_web_post_button(
            "Restart", "/settings/connectors/mailserver/restart", "default", NULL));
    htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(buttons));

    /* each inbox: whose, where, and how new mail reaches the agent */
    if (inboxes == NULL || json_array_get_length(inboxes) == 0)
        clawt_web_add(body, clawt_web_row(
            "Inboxes", "none; add an agentmail or stalwart integration, then "
                       "`clawtilla inbox provision <agent> <integration>`"));
    for (i = 0; inboxes != NULL && i < json_array_get_length(inboxes); i++) {
        JsonObject *one = json_array_get_object_element(inboxes, i);
        const gchar *wake = clawt_web_member(one, "wake", "off");
        const gchar *address = clawt_web_member(one, "address", "");
        const gchar *problem = clawt_web_member(one, "error", NULL);
        g_autofree gchar *name = g_strdup_printf("%s · %s",
            clawt_web_member(one, "agent", "?"), clawt_web_member(one, "label", "?"));
        g_autofree gchar *how = g_strcmp0(wake, "delayed") == 0
            ? g_strdup_printf("wakes after %" G_GINT64_FORMAT " min unread",
                              clawt_web_member_int(one, "wake_delay_minutes", 10))
            : g_strdup(g_strcmp0(wake, "immediate") == 0 ? "wakes at once"
                                                         : "never wakes");
        g_autofree gchar *line = g_strdup_printf("%s (%s) — %s%s%s%s",
            *address != '\0' ? address : "not provisioned",
            clawt_web_member(one, "service", "?"), how,
            clawt_web_member_bool(one, "streaming", FALSE) ? ", live" : "",
            problem != NULL ? " — " : "", problem != NULL ? problem : "");
        g_autofree gchar *check = g_strdup_printf(
            "/settings/connectors/inbox/%s/%s/check",
            clawt_web_member(one, "agent", ""), clawt_web_member(one, "label", ""));

        clawt_web_add(body, clawt_web_row(name, line));
        if (clawt_web_member_bool(one, "live", FALSE)) {
            g_autoptr(HtmxDiv) row = htmx_div_new();

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            clawt_web_add(row, clawt_web_post_button("Check now", check,
                                                     "default", NULL));
            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
        }
    }

    htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
}

static void
add_broker_card(ClawtWebApp *app, HtmxDiv *box)
{
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "broker.status",
                                                   NULL);
    JsonObject *status = clawt_web_root(reply);
    gboolean enabled = clawt_web_member_bool(status, "enabled", FALSE);
    const gchar *nick = clawt_web_member(status, "state", NULL);
    const gchar *detail = clawt_web_member(status, "detail", NULL);
    const gchar *url = clawt_broker_status_open_url(status);
    const gchar *refusal = clawt_web_member(status, "refusal", NULL);
    gint state = (gint)CLAWT_BROKER_STATE_DISABLED;
    g_autofree gchar *title = NULL;
    g_autoptr(HtmxDiv) card = NULL;
    g_autoptr(HtmxDiv) buttons = htmx_div_new();
    HtmxElement *body;

    if (status == NULL)
        return;

    if (nick != NULL)
        clawt_enum_from_nick(CLAWT_TYPE_BROKER_STATE, nick, &state);

    title = g_strdup_printf("%s — %s",
                            clawt_web_member(status, "label",
                                             "Integration broker"),
                            clawt_broker_state_label((ClawtBrokerState)state));
    card = clawt_web_card(title, "Integration broker");
    body = clawt_web_card_body(card);

    if (!enabled) {
        clawt_web_add(body, clawt_web_row(
            "Off", "set broker.enabled to run it; clawtilla then pulls its "
                   "image and starts it with the daemon"));
    } else {
        if (refusal != NULL)
            clawt_web_add(body, clawt_web_row("Refused", refusal));

        if (detail != NULL)
            clawt_web_add(body, clawt_web_row("Now", detail));

        clawt_web_add(body, clawt_web_row("Image",
                                          clawt_web_member(status, "image",
                                                           "?")));
    }

    /*
     * The dashboard is where SaaS sign-ins happen, with the person's own
     * OAuth clients; a new tab, because this page is the fleet.
     */
    if (url != NULL && state == CLAWT_BROKER_STATE_RUNNING) {
        g_autoptr(HtmxDiv) line = htmx_div_new();
        g_autoptr(HtmxA) link = htmx_a_new_with_href(url);

        htmx_element_set_attribute(HTMX_ELEMENT(link), "target", "_blank");
        htmx_element_set_attribute(HTMX_ELEMENT(link), "rel", "noopener");
        htmx_node_set_text_content(HTMX_NODE(link), "Open the dashboard");
        htmx_node_add_child(HTMX_NODE(line), HTMX_NODE(link));
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(line));
    } else if (url != NULL && enabled) {
        clawt_web_add(body, clawt_web_row("Dashboard", url));
    }

    htmx_element_add_class(HTMX_ELEMENT(buttons), "btn-row");

    if (enabled && (state == CLAWT_BROKER_STATE_STOPPED ||
                    state == CLAWT_BROKER_STATE_ERROR))
        clawt_web_add(buttons, clawt_web_post_button(
            "Start", "/settings/connectors/broker/start", "primary", NULL));

    if (state == CLAWT_BROKER_STATE_STARTING ||
        state == CLAWT_BROKER_STATE_RUNNING ||
        state == CLAWT_BROKER_STATE_ERROR)
        clawt_web_add(buttons, clawt_web_post_button(
            "Stop", "/settings/connectors/broker/stop", "default",
            "Stop the integration broker? Its data stays."));

    if (enabled && (state == CLAWT_BROKER_STATE_RUNNING ||
                    state == CLAWT_BROKER_STATE_ERROR))
        clawt_web_add(buttons, clawt_web_post_button(
            "Restart", "/settings/connectors/broker/restart", "default",
            NULL));

    /*
     * Tailscale Serve: the dashboard over https on the tailnet, so a
     * browser on any of the person's devices opens it and SaaS sign-ins
     * come back to it.  Set up by the daemon on its own machine, so the
     * link above is right wherever this page is read.
     */
    if (enabled) {
        g_autofree gchar *caption = clawt_broker_serve_caption(status);
        JsonObject *serve = clawt_web_member_object(status, "serve");
        gboolean serving = clawt_web_member_bool(serve, "enabled", FALSE);

        clawt_web_add(body, clawt_web_row("Tailscale Serve", caption));
        clawt_web_add(buttons, clawt_web_post_button(
            serving ? "Stop serving on the tailnet"
                    : "Serve over HTTPS on the tailnet",
            serving ? "/settings/connectors/broker/serve/off"
                    : "/settings/connectors/broker/serve/on",
            "default",
            serving ? "Take the dashboard off the tailnet's https? The "
                      "gateway restarts with its loopback URLs."
                    : NULL));
    }

    htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(buttons));
    htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
}

static HtmxElement *
connectors_content(ClawtWebApp *app)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "connector.list",
                                                   NULL);
    g_autoptr(JsonNode) catalog = clawt_web_app_call(app, "connector.catalog",
                                                     NULL);
    JsonArray *list = clawt_web_member_array(clawt_web_root(reply),
                                             "connectors");
    JsonArray *available = clawt_web_member_array(clawt_web_root(catalog),
                                                  "connectors");
    gint64 min_tools = clawt_web_member_int(clawt_web_root(reply),
                                            "directory_min_tools", 40);
    gint64 min_chars = clawt_web_member_int(clawt_web_root(reply),
                                            "directory_min_chars", 100000);
    guint i;

    add_broker_card(app, box);
    add_mail_card(app, box);

    {
        g_autoptr(HtmxDiv) registry_row = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(registry_row), "btn-row");
        clawt_web_add(registry_row, clawt_web_post_button(
            "Import registry", "/settings/connectors/registry-refresh",
            "default", NULL));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(registry_row));
    }

    if (list == NULL || json_array_get_length(list) == 0)
        clawt_web_add(box, clawt_web_empty("No connectors", NULL));

    for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
        JsonObject *connector = json_array_get_object_element(list, i);
        const gchar *name = clawt_web_member(connector, "name", "?");
        g_autofree gchar *escaped = g_uri_escape_string(name, NULL, FALSE);
        /*
         * The members connector.list actually sends.  This read `type`,
         * `status` and `scopes` -- none of which it has ever sent -- so
         * the subtitle was blank, the status was the literal fallback
         * "not authorised" for every connector including a working one,
         * and the granted scopes never appeared.
         */
        g_autofree gchar *subtitle = clawt_connector_row_subtitle(
            clawt_web_member(connector, "provider", NULL),
            clawt_web_member(connector, "account", NULL));
        g_autoptr(HtmxDiv) card = clawt_web_card(name, subtitle);
        HtmxElement *body = clawt_web_card_body(card);
        gboolean sign_in = clawt_web_member_bool(connector, "sign_in", FALSE);
        g_autofree gchar *sign_in_label = clawt_connector_sign_in_label(
            clawt_web_member(connector, "auth_server", NULL));
        g_autoptr(HtmxDiv) row = htmx_div_new();
        gint64 expires = clawt_web_member_int(connector, "expires_at", 0);
        const gchar *status = clawt_connector_state_label(
            clawt_connector_state(
                clawt_web_member_bool(connector, "connected", FALSE),
                expires,
                clawt_web_member_bool(connector, "renewable", FALSE), 0));
        g_autofree gchar *refresh = g_strdup_printf(
            "/settings/connectors/%s/refresh", escaped);
        g_autofree gchar *revoke = g_strdup_printf(
            "/settings/connectors/%s/revoke", escaped);
        g_autofree gchar *remove = g_strdup_printf(
            "/settings/connectors/%s/remove", escaped);

        clawt_web_add(body, clawt_web_row("Status", status));

        /*
         * A server that refused the agent's last call says so here, and
         * a sign-in discovery found says where it happens -- the button
         * below is the fix for both.
         */
        if (clawt_web_member_bool(connector, "needs_sign_in", FALSE))
            clawt_web_add(body, clawt_web_row(
                "Server", "refused the agent's last call (401); sign in "
                          "again"));

        if (clawt_web_member(connector, "auth_server", NULL) != NULL)
            clawt_web_add(body, clawt_web_row(
                "Signs in at", clawt_web_member(connector, "auth_server", "")));

        if (expires > 0) {
            g_autoptr(GDateTime) when =
                g_date_time_new_from_unix_local(expires);
            g_autofree gchar *text = (when != NULL)
                ? g_date_time_format(when, "%Y-%m-%d %H:%M") : NULL;

            clawt_web_add(body, clawt_web_row("Expires",
                                              text != NULL ? text : ""));
        }

        if (clawt_web_member(connector, "granted_scopes", NULL) != NULL)
            clawt_web_add(body, clawt_web_row(
                "Granted scopes",
                clawt_web_member(connector, "granted_scopes", "")));

        /*
         * How many tools, and whether agents see them as a directory --
         * libclawt's sentence, the one the other clients draw too.
         */
        {
            const gchar *directory = clawt_web_member(connector, "directory",
                                                      "auto");
            g_autofree gchar *tools_line = clawt_mcp_directory_status_label(
                directory,
                clawt_web_member_int(connector, "tool_count", -1),
                clawt_web_member_int(connector, "tool_chars", 0),
                min_tools, min_chars);

            clawt_web_add(body, clawt_web_row("Tools", tools_line));
            clawt_web_add(body, directory_form(escaped, directory));
        }

        clawt_web_add(body, clawt_web_budget_form(
            escaped, clawt_web_member_int(connector, "max_result_bytes", -1),
            clawt_web_member(connector, "max_result_label", NULL)));
        clawt_web_add(body, clawt_web_apps_form(
            escaped, clawt_web_member_bool(connector, "show_apps", FALSE)));

        htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");

        {
            g_autofree gchar *begin = g_strdup_printf(
                "/settings/connectors/%s/authorize", escaped);

            /* a POST: it opens a sign-in, and may register a client */
            clawt_web_add(row, clawt_web_post_button(
                sign_in ? sign_in_label : "Authorize", begin, "primary",
                NULL));
        }

        clawt_web_add(row, clawt_web_post_button("Refresh", refresh,
                                                 "default", NULL));
        clawt_web_add(row, clawt_web_post_button(
            "Revoke", revoke, "default",
            "Revoke this credential? Where the provider offers it this "
            "calls their revocation endpoint; where it does not, only our "
            "copy goes."));
        clawt_web_add(row, clawt_web_post_button(
            "Remove", remove, "danger",
            "Remove this connector? Its credential is given up first."));

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    /*
     * Servers with many tools: the two thresholds `auto` measures a
     * connector against.  Per connector the choice is on its own card.
     */
    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Servers with many tools",
            "Past either of these, a connector set to Auto reaches agents "
            "as a directory -- search, describe and call -- unless the "
            "agent's CLI searches tools itself, as Claude Code does.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) form = clawt_web_form(
            "/settings/connectors/directory-thresholds");
        g_autofree gchar *tools_text = g_strdup_printf("%" G_GINT64_FORMAT,
                                                       min_tools);
        g_autofree gchar *chars_text = g_strdup_printf("%" G_GINT64_FORMAT,
                                                       min_chars);

        clawt_web_add(form, clawt_web_field("More tools than",
                                            "directory_min_tools",
                                            tools_text, "40"));
        clawt_web_add(form, clawt_web_field(
            "More characters of tool definitions than",
            "directory_min_chars", chars_text, "100000"));

        {
            g_autoptr(HtmxDiv) buttons = htmx_div_new();
            g_autoptr(HtmxButton) save = clawt_web_button("Save", "primary");

            htmx_element_add_class(HTMX_ELEMENT(buttons), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(save), "type", "submit");
            htmx_node_add_child(HTMX_NODE(buttons), HTMX_NODE(save));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(buttons));
        }

        clawt_web_form_track(form);
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Results bigger than the budget",
            "A connector tool result past this many bytes is trimmed before "
            "the agent reads it, with a note at both ends, and kept whole "
            "for a day so the agent can query the rest. A connector can set "
            "its own.");
        HtmxElement *body = clawt_web_card_body(card);

        clawt_web_add(body, clawt_web_fleet_budget(clawt_web_member_int(
            clawt_web_root(reply), "max_result_bytes",
            clawt_mcp_result_default_budget())));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Add a connector",
            "The credential never reaches the agent: the relay reads the "
            "0600 file itself and hands it to the server it starts.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) form = clawt_web_form("/settings/connectors/add");
        g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
        g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);

        for (i = 0; available != NULL &&
                    i < json_array_get_length(available); i++) {
            JsonObject *entry = json_array_get_object_element(available, i);
            const gchar *id = clawt_web_member(entry, "id", NULL);

            if (id == NULL)
                continue;

            g_ptr_array_add(ids, g_strdup(id));
            g_ptr_array_add(labels, g_strdup_printf(
                "%s — %s", clawt_web_member(entry, "name", id),
                clawt_web_member(entry, "summary", "")));
        }

        g_ptr_array_add(ids, NULL);
        g_ptr_array_add(labels, NULL);

        clawt_web_add(form, clawt_web_select_field(
            "Service", "type", (const gchar *const *)ids->pdata,
            (const gchar *const *)labels->pdata, NULL));
        clawt_web_add(form, clawt_web_field(
            "Server URL", "url", NULL,
            "any remote MCP server -- it says where to sign in"));
        clawt_web_add(form, clawt_web_field("Name", "name", NULL,
                                            "from the URL if empty"));

        /*
         * Said on the field, not only in the refusal: the label is what
         * the agent's tools are named for once there are two accounts.
         */
        clawt_web_add(form, clawt_web_field(
            "Account label", "account", NULL,
            "work, personal -- required for a second account"));
        clawt_web_add(form, clawt_web_field(
            "Client id", "client_id", NULL,
            "from the service's own developer settings"));

        {
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) add = clawt_web_button("Add", "primary");

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(add), "type", "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(add));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
        }

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

/*
 * The registry is imported by id, not by name, so this page's own list
 * of *connected* accounts never changes from a refresh -- what changes
 * is what "Add a connector" offers, which already re-asks
 * `connector.catalog` on every render.  This handler's only job is to
 * say what happened, in a fleet's own words: how many, or why not (most
 * often that connectors.registry_enabled is still off).
 */
static HtmxResponse *
on_registry_refresh(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    g_autofree gchar *done = NULL;
    ClawtWebApp *app = user_data;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;

    (void)params;

    reply = clawt_web_app_call(app, "connector.registry_refresh", NULL);

    if (reply == NULL) {
        failure = g_strdup(clawt_web_app_last_error(app));
    } else {
        gint64 imported = clawt_web_member_int(clawt_web_root(reply),
                                               "imported", 0);

        done = g_strdup_printf(
            "Imported %" G_GINT64_FORMAT " connector%s from the registry.",
            imported, imported == 1 ? "" : "s");
    }

    content = connectors_content(app);

    if (failure != NULL)
        return settings_response(app, request, "connectors", content,
                                 failure, TRUE);

    return settings_response(app, request, "connectors", content, done,
                             FALSE);
}

/*
 * Who a shared folder reaches, in a phrase.
 *
 * Said on every card rather than only the scoped ones: a list where most
 * rows say nothing and one says "team backend" invites reading the
 * silent ones as unknown rather than as everybody.
 */
static gchar *
folders_describe_scope(JsonObject *mount)
{
    const gchar *scope = clawt_web_member(mount, "scope", "all");
    g_autoptr(GString) out = NULL;
    static const gchar *const keys[] = { "agents", "teams", NULL };
    gsize k;

    if (g_strcmp0(scope, "all") == 0)
        return g_strdup("every agent");

    if (g_strcmp0(scope, "none") == 0)
        return g_strdup("nobody");

    out = g_string_new(NULL);

    for (k = 0; keys[k] != NULL; k++) {
        JsonArray *items = clawt_web_member_array(mount, keys[k]);
        guint i;

        for (i = 0; items != NULL && i < json_array_get_length(items); i++) {
            if (out->len > 0)
                g_string_append(out, ", ");

            g_string_append_printf(out, "%s %s",
                                   g_strcmp0(keys[k], "teams") == 0
                                       ? "team" : "agent",
                                   json_array_get_string_element(items, i));
        }
    }

    /*
     * A `selected` scope naming nothing reaches nobody, and saying so
     * matters: it is the state a half-finished edit leaves behind.
     */
    return out->len > 0 ? g_strdup(out->str) : g_strdup("nobody (no list)");
}

/* ── Shared folders ──────────────────────────────────────────────── */

static HtmxElement *
folders_content(ClawtWebApp *app)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "defaults.mount.list",
                                                   NULL);
    JsonArray *mounts = clawt_web_member_array(clawt_web_root(reply),
                                               "mounts");
    guint i;

    /*
     * A folder scoped to an agent or a team that is not there. Above the
     * list, because it is the reason somebody came looking.
     */
    clawt_web_warnings(HTMX_ELEMENT(box), reply);

    if (mounts == NULL || json_array_get_length(mounts) == 0)
        clawt_web_add(box, clawt_web_empty(
            "Nothing shared yet",
            "A directory added here reaches every agent that has a "
            "computer, including ones you create later."));

    for (i = 0; mounts != NULL && i < json_array_get_length(mounts); i++) {
        JsonObject *mount = json_array_get_object_element(mounts, i);
        const gchar *source = clawt_web_member(mount, "source", "");
        const gchar *target = clawt_web_member(mount, "target", "");
        const gchar *mode = clawt_web_member(mount, "mode", "rw");
        g_autoptr(HtmxDiv) card = clawt_web_card(source, NULL);
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) form = clawt_web_form("/settings/folders/remove");
        g_autoptr(HtmxDiv) row = htmx_div_new();

        /*
         * Both paths, always. An agent's own tools run on the host and
         * its shell runs inside the computer, so a shared folder has two
         * names -- and telling somebody only one is how they go looking
         * for a file at a path that does not exist on the machine they
         * are on.
         */
        clawt_web_add(body, clawt_web_row("Path inside", target));
        clawt_web_add(body, clawt_web_row(
            "Mode", g_strcmp0(mode, "ro") == 0 ? "read-only" : "writable"));

        /*
         * Said on every card rather than only the scoped ones. A list
         * where most rows say nothing and one says "team backend"
         * invites reading the silent ones as unknown rather than as
         * everybody.
         */
        {
            g_autofree gchar *who = folders_describe_scope(mount);

            clawt_web_add(body, clawt_web_row("Who gets it", who));
        }

        /*
         * The target travels as a form field, not in the path.
         *
         * It is always an absolute path, so a route parameter holding
         * one is always percent-encoded -- and an encoded slash does not
         * match a `:target` segment, so the first version of this button
         * answered 404 for every folder there could ever be. A form
         * field has no such problem and needs no escaping decision.
         */
        {
            g_autoptr(HtmxButton) stop =
                clawt_web_button("Stop sharing", "danger");

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(stop), "type", "submit");
            htmx_element_set_attribute(
                HTMX_ELEMENT(stop), "hx-confirm",
                "Stop sharing this folder with every agent?");

            clawt_web_add(form, clawt_web_hidden("target", target));
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(stop));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        }

        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        static const gchar *const modes[] = { "rw", "ro", NULL };
        static const gchar *const mode_labels[] = {
            "Writable", "Read-only", NULL
        };
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Share a folder",
            "Container, distrobox and VM agents get it. A host agent does "
            "not: there a mount is the confinement allowlist rather than a "
            "shared folder, and widening that is not something a default "
            "should do quietly.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) form = clawt_web_form("/settings/folders/add");

        clawt_web_add(form, clawt_web_field("Path on this machine", "source",
                                            NULL, "~/source"));
        clawt_web_add(form, clawt_web_field(
            "Path inside", "target", NULL,
            "empty means the same path, which is usually what you want"));
        clawt_web_add(form, clawt_web_select_field("Mode", "mode", modes,
                                                   mode_labels, "rw"));
        /*
         * One field, like the GTK dialog.  A name is a team or an agent
         * and the fleet already knows which, so two boxes ask somebody
         * to classify something the daemon can -- and getting it wrong
         * shares the folder with nobody, silently, which is exactly what
         * happened.
         */
        clawt_web_add(form, clawt_web_field(
            "Teams or agents", "who", NULL,
            "empty means every agent; otherwise names, comma separated"));

        {
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) add = clawt_web_button("Share", "primary");

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(add), "type", "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(add));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
        }

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));

        clawt_web_add(body, clawt_web_text(
            "Naming a team covers everyone on it, including whoever joins "
            "later -- which is the whole reason teams exist. Name neither "
            "and it goes to every agent that has a computer.",
            "small muted"));
        clawt_web_add(body, clawt_web_text(
            "An agent that declares its own folder at the same path wins "
            "there, and one can decline all of them with "
            "computer.default_mounts: false. A folder reaches an agent's "
            "computer when it is next started.", "small muted"));

        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    /*
     * The network's answer to the same question: what a gated agent may
     * reach beyond the public internet.  Beside the folders because both
     * are fleet-wide grants; the label and the sentence are the
     * library's, so the three clients agree.
     */
    {
        g_autoptr(JsonNode) allow = clawt_web_app_call(app,
                                                       "egress.allow.list",
                                                       NULL);
        JsonArray *entries = clawt_web_member_array(clawt_web_root(allow),
                                                    "entries");
        const gchar *problem = clawt_web_member(clawt_web_root(allow),
                                                "problem", NULL);
        g_autoptr(HtmxDiv) card = clawt_web_card(
            clawt_egress_allowlist_label(),
            clawt_egress_allowlist_explanation());
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) add_form = clawt_web_form("/settings/egress/add");
        guint e;

        if (problem != NULL)
            clawt_web_add(body, clawt_web_notice(problem, "bad"));

        if (entries == NULL || json_array_get_length(entries) == 0)
            clawt_web_add(body, clawt_web_text(
                "Public internet only: not this machine, your LAN or your "
                "tailnet.", "small muted"));

        for (e = 0; entries != NULL && e < json_array_get_length(entries);
             e++) {
            const gchar *entry = json_array_get_string_element(entries, e);
            g_autoptr(HtmxForm) form =
                clawt_web_form("/settings/egress/remove");
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) remove =
                clawt_web_button("Remove", "danger");

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            clawt_web_add(row, clawt_web_text(entry, "mono"));
            htmx_element_set_attribute(HTMX_ELEMENT(remove), "type",
                                       "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(remove));
            clawt_web_add(form, clawt_web_hidden("entry", entry));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        }

        clawt_web_add(add_form, clawt_web_field(
            "Address, network or host name", "entry", NULL,
            "100.101.102.103, 192.168.1.0/24, nas.example.ts.net:5000"));

        {
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) add = clawt_web_button("Allow", "primary");

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(add), "type", "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(add));
            htmx_node_add_child(HTMX_NODE(add_form), HTMX_NODE(row));
        }

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(add_form));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

/* ── Appearance ──────────────────────────────────────────────────── */

static HtmxElement *
appearance_content(HtmxRequest *request)
{
    g_autoptr(GPtrArray) themes = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) theme_labels = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(ClawtWebLook) look = clawt_web_look_from_request(request);
    guint t;
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(HtmxForm) form = clawt_web_form("/settings/appearance");
    g_autofree gchar *font_size = NULL;
    g_autofree gchar *mono_size = NULL;

    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Theme",
            "Kept in this browser rather than in clawtilla.yaml, for the "
            "same reason the GTK client keeps its own: a theme is about "
            "the screen you are sitting at, not about the fleet. Connect "
            "to another daemon and it comes with you.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxDiv) row = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(row), "field");

        /*
         * Built from the library's list rather than named here. The copy
         * that used to sit at the top of this function offered three
         * schemes while the GTK combo offered four, so the palette added
         * to clawt-appearance.c was selectable in one client and not the
         * other -- and `make parity` saw nothing, because a colour
         * scheme sends no IPC frame and is no slash command.
         */
        for (t = 0; t < clawt_appearance_scheme_count(); t++) {
            g_ptr_array_add(themes,
                            g_strdup(clawt_appearance_scheme_nth_nick(t)));
            g_ptr_array_add(theme_labels,
                            g_strdup(clawt_appearance_scheme_nth_label(t)));
        }

        g_ptr_array_add(themes, NULL);
        g_ptr_array_add(theme_labels, NULL);

        clawt_web_add(row, clawt_web_select_field(
            "Colour scheme", "theme",
            (const gchar *const *)themes->pdata,
            (const gchar *const *)theme_labels->pdata,
            look->theme != NULL
                ? look->theme
                : clawt_appearance_theme_nick(CLAWT_THEME_SYSTEM)));
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));

        /*
         * "Follow the system" means exactly that. It emits no rule at
         * all, rather than naming whatever the browser currently uses --
         * the two look identical on screen and diverge for ever
         * afterwards, because one keeps following and the other has
         * quietly frozen.
         */
        clawt_web_add(body, clawt_web_text(
            "Following the system keeps following it. Choosing light or "
            "dark freezes it here.", "small muted"));

        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(card));
    }

    font_size = (look->font_size > 0)
                ? g_strdup_printf("%d", look->font_size) : NULL;
    mono_size = (look->mono_size > 0)
                ? g_strdup_printf("%d", look->mono_size) : NULL;

    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Fonts",
            "Left empty, each of these follows whatever this browser is "
            "set to. A name here is a CSS family, so anything installed "
            "on the machine looking at the page works.");
        HtmxElement *body = clawt_web_card_body(card);

        clawt_web_add(body, clawt_web_field(
            "Interface font", "font", look->font,
            "empty follows the browser -- try Cantarell, or Helvetica Neue"));
        clawt_web_add(body, clawt_web_field(
            "Interface size (px)", "font_size", font_size,
            "empty follows the browser; 8 to 32"));
        clawt_web_add(body, clawt_web_field(
            "Code font", "mono", look->mono,
            "empty follows the browser -- try JetBrains Mono, or Menlo"));
        clawt_web_add(body, clawt_web_field(
            "Code size (px)", "mono_size", mono_size,
            "empty follows the browser; 8 to 32"));

        /*
         * The code font reaches chat messages as well as the console.
         * In the GTK client it did not for a long time, because Pango's
         * <tt> resolves through fontconfig's generic monospace alias and
         * is not reachable from GTK CSS -- so a code font applied
         * everywhere except where people actually read code.
         */
        clawt_web_add(body, clawt_web_text(
            "The code font applies to the exec console, inline code in "
            "messages, and every value shown in monospace.",
            "small muted"));

        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(card));
    }

    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Reading",
            "How wide the conversation runs and how far apart one "
            "person's messages sit from the next. Left empty, both "
            "follow the shipped values.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(GPtrArray) unit_nicks =
            g_ptr_array_new_with_free_func(g_free);
        g_autoptr(GPtrArray) unit_labels =
            g_ptr_array_new_with_free_func(g_free);
        g_autofree gchar *measure = (look->measure > 0)
                                    ? g_strdup_printf("%d", look->measure)
                                    : NULL;
        g_autofree gchar *run_gap = (look->run_gap > 0)
                                    ? g_strdup_printf("%d", look->run_gap)
                                    : NULL;
        g_autofree gchar *measure_hint = g_strdup_printf(
            "%d to %d percent, %d to %d characters, or %d to %d pixels",
            CLAWT_APPEARANCE_MIN_PERCENT, CLAWT_APPEARANCE_MAX_PERCENT,
            CLAWT_APPEARANCE_MIN_COLUMNS, CLAWT_APPEARANCE_MAX_COLUMNS,
            CLAWT_APPEARANCE_MIN_MEASURE, CLAWT_APPEARANCE_MAX_MEASURE);
        g_autofree gchar *gap_hint = g_strdup_printf(
            "empty follows the shipped gap; up to %d",
            CLAWT_APPEARANCE_MAX_RUN_SPACING);
        guint u;

        /*
         * Walked from the library rather than named here, for the
         * reason the colour schemes above already record: two
         * hand-written lists is how a value came to be offered by one
         * client and not the other, with `make parity` reporting OK
         * because a choice like this sends no IPC frame.
         */
        for (u = 0; u < clawt_measure_unit_count(); u++) {
            ClawtMeasureUnit at = clawt_measure_unit_nth(u);

            g_ptr_array_add(unit_nicks,
                            g_strdup(clawt_measure_unit_nick(at)));
            g_ptr_array_add(unit_labels,
                            g_strdup(clawt_measure_unit_label(at)));
        }

        g_ptr_array_add(unit_nicks, NULL);
        g_ptr_array_add(unit_labels, NULL);

        clawt_web_add(body, clawt_web_select_field(
            "Column width", "measure_unit",
            (const gchar *const *)unit_nicks->pdata,
            (const gchar *const *)unit_labels->pdata,
            clawt_measure_unit_nick(look->measure_unit)));
        clawt_web_add(body, clawt_web_field(
            "How much", "measure", measure, measure_hint));
        clawt_web_add(body, clawt_web_field(
            "Gap between runs (px)", "run_gap", run_gap, gap_hint));

        /*
         * The bounds come from the library, not from numbers written
         * here.  Two clients each with their own idea of what is
         * allowed is exactly the drift the parity check exists for, and
         * a hint that disagreed with the clamp would be worse than no
         * hint at all.
         */
        clawt_web_add(body, clawt_web_text(
            "The conversation takes nine tenths of the window unless you "
            "say otherwise. A share follows the window, a character "
            "count follows your font, and a pixel width follows neither "
            "and is exact.",
            "small muted"));

        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(card));
    }

    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Agent list",
            "A description is what tells you which agent to ask. A fleet "
            "of them is also the reason the list stops fitting on a "
            "screen.");
        HtmxElement *body = clawt_web_card_body(card);
        static const gchar *const nicks[] = { "1", "0", NULL };
        static const gchar *const labels[] = {
            "Under each name", "On hover only", NULL
        };

        /*
         * A select rather than a checkbox, because an unchecked box
         * sends no field at all -- so "off" and "the form did not carry
         * this" would arrive identically, and the handler could not
         * tell somebody turning descriptions off from a request that
         * never mentioned them.
         */
        clawt_web_add(body, clawt_web_select_field(
            "Descriptions", "agent_desc", nicks, labels,
            look->hide_descriptions ? "0" : "1"));

        clawt_web_add(body, clawt_web_text(
            "On hover only keeps the description on the row's tooltip "
            "rather than losing it.",
            "small muted"));

        /* faces that move, or still ones (0.53.0); a select, as above */
        {
            static const gchar *const face_nicks[] = { "1", "0", NULL };
            static const gchar *const face_labels[] = {
                "Blink and watch the pointer", "Still", NULL
            };

            clawt_web_add(body, clawt_web_select_field(
                "Faces", "faces", face_nicks, face_labels,
                look->still_faces ? "0" : "1"));
            clawt_web_add(body, clawt_web_text(
                "Faces are also still whenever this browser asks for "
                "reduced motion.", "small muted"));
        }

        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(card));
    }

    {
        g_autoptr(HtmxDiv) row = htmx_div_new();
        g_autoptr(HtmxButton) save = clawt_web_button("Apply", "primary");
        g_autoptr(HtmxButton) reset = clawt_web_post_button(
            "Follow the browser for everything", "/settings/appearance/reset",
            "default", NULL);

        htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
        htmx_element_set_attribute(HTMX_ELEMENT(save), "type", "submit");
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(save));
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(reset));
        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
    }

    htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(form));

    return HTMX_ELEMENT(g_steal_pointer(&box));
}


/* ── Connections ─────────────────────────────────────────────────── */

/*
 * The profiles live in the client's own config, never in clawtilla.yaml.
 *
 * The point of a profile is to reach a daemon somewhere else, and a
 * laptop connecting to a workstation may have no fleet and no
 * clawtilla.yaml at all -- so reading the daemon's config to find out how
 * to reach a different daemon is backwards. The file is 0600 and holds
 * bearer tokens on purpose: the token *is* the thing being remembered,
 * and a second file to manage would mean most people keeping it in shell
 * history instead.
 */
static HtmxElement *
connections_content(ClawtWebApp *app)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autofree gchar *path = clawt_connection_list_default_path();
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) list = clawt_connection_list_load(path, &error);
    const gchar *current = clawt_web_app_get_connection_name(app);
    guint i;

    /*
     * Said before anything else, because it is the one way this differs
     * from the GTK client: there is one connection here and many
     * browsers, so switching moves everybody.
     */
    clawt_web_add(box, clawt_web_notice(
        "There is one connection for this whole server. Switching moves "
        "every browser looking at it, not just this one.", "info"));

    if (error != NULL)
        clawt_web_add(box, clawt_web_notice(error->message, "bad"));

    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Saved daemons", path);
        HtmxElement *body = clawt_web_card_body(card);

        if (list == NULL || list->len == 0)
            clawt_web_add(body, clawt_web_empty(
                "No profiles saved",
                "Add one below. Until then this server talks to whatever "
                "--socket it was started with."));

        for (i = 0; list != NULL && i < list->len; i++) {
            ClawtConnection *connection = g_ptr_array_index(list, i);
            const gchar *name = clawt_connection_get_name(connection);
            g_autofree gchar *described =
                clawt_connection_describe(connection);
            g_autofree gchar *escaped = g_uri_escape_string(name, NULL,
                                                            FALSE);
            g_autofree gchar *use = g_strdup_printf(
                "/settings/connections/%s/use", escaped);
            g_autofree gchar *forget = g_strdup_printf(
                "/settings/connections/%s/forget", escaped);
            g_autofree gchar *check = g_strdup_printf(
                "/settings/connections/%s/check", escaped);
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxDiv) head = htmx_div_new();
            g_autoptr(HtmxDiv) actions = htmx_div_new();

            htmx_element_add_class(HTMX_ELEMENT(row), "list-item");
            htmx_element_add_class(HTMX_ELEMENT(head), "list-item-head");

            {
                g_autoptr(HtmxSpan) label = htmx_span_new();

                htmx_element_add_class(HTMX_ELEMENT(label),
                                       "list-item-title");
                htmx_node_set_text_content(HTMX_NODE(label), name);
                htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(label));
            }

            if (g_strcmp0(name, current) == 0)
                clawt_web_add(head, clawt_web_badge("in use", "good"));

            if (clawt_connection_get_token(connection) != NULL)
                clawt_web_add(head, clawt_web_badge("token", "info"));

            /*
             * Whether that machine is up, as far as anybody has asked.
             *
             * Every entry was drawn identically whether the daemon
             * behind it was running, stopped, unreachable or holding a
             * token that no longer matched -- and the only way to find
             * out was to switch to it and fail, which is a destructive
             * way to ask a read-only question.
             *
             * Nothing is drawn until somebody presses Check: an absent
             * verdict is honest, and "unreachable" about a host nobody
             * asked about would not be.
             */
            {
                ClawtConnectionStatus *status =
                    clawt_web_app_connection_status(app, name);

                if (status != NULL)
                    clawt_web_add(head, clawt_web_badge(
                        clawt_reachability_word(status->reach),
                        status->reach == CLAWT_REACH_REACHABLE ? "good"
                                                               : "bad"));

                if (status != NULL &&
                    status->reach == CLAWT_REACH_REACHABLE &&
                    status->version != NULL) {
                    g_autofree gchar *detail = g_strdup_printf(
                        "clawtillad %s, %u agent%s", status->version,
                        status->agents, status->agents == 1 ? "" : "s");

                    clawt_web_add(head,
                                  clawt_web_badge(detail, "neutral"));
                }
            }

            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(head));

            /*
             * describe() names the socket or the host and port. It never
             * names the token -- nothing prints a bearer token from a
             * listing.
             */
            clawt_web_add(row, clawt_web_text(described, "small muted mono"));

            htmx_element_add_class(HTMX_ELEMENT(actions), "btn-row");
            /*
             * Read-only, and first: it is the question somebody has
             * before they decide whether to press Connect, and until now
             * pressing Connect was the only way to ask it.
             */
            clawt_web_add(actions, clawt_web_post_button(
                "Check", check, NULL, NULL));
            clawt_web_add(actions, clawt_web_post_button(
                "Connect", use, "primary",
                "Point this server at that daemon? Every open page moves "
                "with it."));
            clawt_web_add(actions, clawt_web_post_button(
                "Forget", forget, "danger",
                "Remove this profile? The daemon itself is untouched."));
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(actions));

            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
        }

        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    /*
     * The easy path first: an address and six digits, and this server
     * gets a token of its own.  Pasting the owner's token stays below
     * for a daemon on a version that cannot pair.
     */
    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Pair with a code",
            "On the daemon's machine run `clawtilla device pair` (or "
            "Settings, Devices, Pair a new device), then enter its address "
            "and the six digits here.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) form =
            clawt_web_form("/settings/connections/pair");
        g_autofree gchar *port = g_strdup_printf("%d",
                                                 CLAWT_DEFAULT_TCP_PORT);

        clawt_web_add(form, clawt_web_field("Name", "name", NULL,
                                            "workstation"));
        clawt_web_add(form, clawt_web_field(
            "Host", "host", NULL, "100.72.0.41, as shown beside the code"));
        clawt_web_add(form, clawt_web_field("Port", "port", port, NULL));
        clawt_web_add(form, clawt_web_secret_field("Code", "code",
                                                   "123 456"));

        {
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) pair = clawt_web_button("Pair", "primary");

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(pair), "type", "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(pair));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
        }

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Or add one by hand",
            "A socket path for one on this machine, or a host, port and "
            "the owner's token (`clawtilla daemon token`) for one somewhere "
            "else.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) form = clawt_web_form("/settings/connections/add");

        clawt_web_add(form, clawt_web_field("Name", "name", NULL,
                                            "workstation"));
        clawt_web_add(form, clawt_web_field(
            "Socket path", "socket", NULL,
            "for a daemon on this machine; leave empty for a remote one"));
        clawt_web_add(form, clawt_web_field(
            "Host", "host", NULL, "100.72.0.41, or a tailnet name"));
        clawt_web_add(form, clawt_web_field("Port", "port", NULL, "7654"));
        clawt_web_add(form, clawt_web_secret_field(
            "Bearer token", "token",
            "what that daemon expects; stored 0600 and never shown again"));

        {
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxButton) add = clawt_web_button("Save", "primary");

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            htmx_element_set_attribute(HTMX_ELEMENT(add), "type", "submit");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(add));
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
        }

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

/* ── Federation ──────────────────────────────────────────────────── */

/*
 * This fleet, the fleets it is linked with, an invite and an accept, and
 * the audit.  Mirrors the GTK and lrg Federation pages: the line under a
 * peer, its dot and an audit row come from libclawt (clawt-fed-view.h).
 * See docs/federation.org.
 */

static HtmxDiv *
fed_tier_select(const gchar *label, const gchar *current)
{
    g_autoptr(GPtrArray) values = g_ptr_array_new();
    g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);
    guint i;

    for (i = 0; i < clawt_fed_tier_count(); i++) {
        ClawtFedTier tier = clawt_fed_tier_nth(i);
        g_ptr_array_add(values, (gpointer)clawt_fed_tier_nick(tier));
        g_ptr_array_add(labels, g_strdup_printf("%s -- %s", clawt_fed_tier_label(tier),
                                                clawt_fed_tier_summary(tier)));
    }
    g_ptr_array_add(values, NULL);
    g_ptr_array_add(labels, NULL);
    return clawt_web_select_field(label, "tier", (const gchar *const *)values->pdata,
                                  (const gchar *const *)labels->pdata, current);
}

static HtmxElement *
fed_invite_card(JsonObject *invite)
{
    g_autoptr(HtmxDiv) card = clawt_web_card(
        "Your invite",
        "Send it to the other fleet's owner. It is a one-use secret, and "
        "anyone holding it can link at the tier it names until it expires.");
    HtmxElement *body = clawt_web_card_body(card);
    const gchar *uri = clawt_web_member(invite, "uri", NULL);
    g_autofree gchar *svg = uri != NULL ? clawt_qr_render_svg(uri, NULL) : NULL;
    g_autofree gchar *words = g_strdup_printf(
        "They will see this fleet's safety words: %s. Tier %s, reached at %s.",
        clawt_web_member(invite, "safety_words", "?"), clawt_web_member(invite, "tier", "?"),
        clawt_web_member(invite, "endpoint", "?"));

    /* The SVG holds numbers and fixed text only (clawt_qr_render_svg()). */
    if (svg != NULL) {
        g_autoptr(HtmxDiv) qr = htmx_div_new();
        htmx_element_add_class(HTMX_ELEMENT(qr), "pair-qr");
        htmx_element_add_class(HTMX_ELEMENT(qr), "fed-invite-qr");
        htmx_node_set_html_content(HTMX_NODE(qr), svg);
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(qr));
    }
    clawt_web_add(body, clawt_web_text(clawt_web_member(invite, "paste", ""), "mono fed-paste"));
    clawt_web_add(body, clawt_web_text(words, "small muted"));
    return HTMX_ELEMENT(g_steal_pointer(&card));
}

static HtmxElement *
fed_preview_card(JsonObject *preview, const gchar *invite_text)
{
    g_autoptr(HtmxDiv) card = clawt_web_card(
        "Accept this invite",
        "Read it first. Nothing is linked until you accept, and the other "
        "fleet's identity is checked against the invite.");
    HtmxElement *body = clawt_web_card_body(card);
    g_autoptr(HtmxForm) form = clawt_web_form("/settings/federation/accept");
    g_autofree gchar *who = g_strdup_printf("%s%s%s", clawt_web_member(preview, "name", "?"),
                                            *clawt_web_member(preview, "owner", "") != '\0'
                                                ? " \302\267 " : "",
                                            clawt_web_member(preview, "owner", ""));

    clawt_web_add(body, clawt_web_row("Fleet", who));
    clawt_web_add(body, clawt_web_row("Fleet id", clawt_web_member(preview, "fleet_id", "?")));
    clawt_web_add(body, clawt_web_row("Safety words", clawt_web_member(preview, "safety_words", "?")));
    clawt_web_add(body, clawt_web_row("Reached at", clawt_web_member(preview, "endpoint", "?")));
    clawt_web_add(body, clawt_web_row("Path", clawt_web_member(preview, "path",
                                      clawt_web_member(preview, "problem", "?"))));
    clawt_web_add(body, clawt_web_row("They give you", clawt_web_member(preview, "tier_summary", "")));
    if (clawt_web_member_bool(preview, "expired", FALSE))
        clawt_web_add(body, clawt_web_notice("This invite has expired; ask for a new one.", "bad"));
    if (clawt_web_member(preview, "already_linked_as", NULL) != NULL)
        clawt_web_add(body, clawt_web_notice("That fleet is already linked here.", "info"));

    clawt_web_add(form, clawt_web_hidden("invite", invite_text));
    clawt_web_add(form, fed_tier_select("What that fleet gets here", "limited"));
    clawt_web_add(form, clawt_web_field("Alias", "alias",
                                        clawt_web_member(preview, "suggested_alias", ""),
                                        "what to call it here"));
    clawt_web_add(form, clawt_web_field("Tags", "tags", NULL, "comma-separated"));
    {
        g_autoptr(HtmxButton) go = clawt_web_button("Link", "primary");
        htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
        clawt_web_add(form, g_steal_pointer(&go));
    }
    htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
    return HTMX_ELEMENT(g_steal_pointer(&card));
}

static HtmxElement *
fed_peer_item(ClawtWebApp *app, JsonObject *peer)
{
    const gchar *alias = clawt_web_member(peer, "alias", "?");
    const gchar *status = clawt_web_member(peer, "status", "active");
    g_autofree gchar *escaped = g_uri_escape_string(alias, NULL, FALSE);
    g_autofree gchar *title = clawt_fed_peer_title(peer);
    g_autofree gchar *summary = clawt_fed_peer_summary(peer);
    g_autoptr(HtmxDiv) row = htmx_div_new();
    g_autoptr(HtmxDiv) head = htmx_div_new();
    g_autoptr(HtmxDiv) actions = htmx_div_new();
    g_autoptr(HtmxElement) details = HTMX_ELEMENT(htmx_details_new());
    g_autoptr(JsonNode) shown = NULL;
    JsonArray *grant;
    JsonArray *problems;
    guint i;

    htmx_element_add_class(HTMX_ELEMENT(row), "list-item");
    htmx_element_add_class(HTMX_ELEMENT(row), "fed-peer");
    htmx_element_add_class(HTMX_ELEMENT(head), "list-item-head");
    {
        g_autoptr(HtmxSpan) dot = htmx_span_new();
        g_autoptr(HtmxSpan) label = htmx_span_new();
        g_autofree gchar *dot_class = g_strdup_printf(
            "fed-health tone-%s", clawt_fed_badge_tone(clawt_web_member(peer, "health_tone", "")));
        htmx_element_add_class(HTMX_ELEMENT(dot), dot_class);
        htmx_element_set_attribute(HTMX_ELEMENT(dot), "title",
                                   clawt_web_member(peer, "health", ""));
        htmx_node_set_text_content(HTMX_NODE(dot),
                                   clawt_fed_health_glyph(clawt_web_member(peer, "health", NULL)));
        htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(dot));
        htmx_element_add_class(HTMX_ELEMENT(label), "list-item-title");
        htmx_node_set_text_content(HTMX_NODE(label), title);
        htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(label));
    }
    {
        g_autoptr(HtmxSpan) badge = clawt_web_badge(
            clawt_web_member(peer, "tier", "?"),
            clawt_fed_badge_tone(clawt_web_member(peer, "tier_tone", "")));
        htmx_element_add_class(HTMX_ELEMENT(badge), "fed-tier");
        clawt_web_add(head, g_steal_pointer(&badge));
    }
    if (clawt_web_member_bool(peer, "hidden", FALSE))
        clawt_web_add(head, clawt_web_badge("hidden", "neutral"));
    if (clawt_web_member_bool(peer, "muted", FALSE))
        clawt_web_add(head, clawt_web_badge("muted", "neutral"));
    htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(head));
    clawt_web_add(row, clawt_web_text(summary, "small muted"));

    htmx_element_add_class(HTMX_ELEMENT(actions), "btn-row");
#define ACTION(label, verb, variant, confirm) do { \
        g_autofree gchar *url_ = g_strdup_printf("/settings/federation/%s/%s", escaped, verb); \
        clawt_web_add(actions, clawt_web_post_button(label, url_, variant, confirm)); \
    } while (0)
    if (g_strcmp0(status, "revoked") != 0) {
        ACTION("Ping", "ping", NULL, NULL);
        ACTION(clawt_web_member_bool(peer, "hidden", FALSE) ? "Show" : "Hide",
               clawt_web_member_bool(peer, "hidden", FALSE) ? "show" : "hide", NULL, NULL);
        ACTION(clawt_web_member_bool(peer, "muted", FALSE) ? "Unmute" : "Mute",
               clawt_web_member_bool(peer, "muted", FALSE) ? "unmute" : "mute", NULL, NULL);
        if (g_strcmp0(status, "pending") == 0)
            ACTION("Approve", "approve", "primary", NULL);
        ACTION("Revoke", "revoke", "danger",
               "Revoke this link? The other fleet is told, and its connections are closed.");
    } else {
        ACTION("Forget", "forget", "danger", NULL);
    }
#undef ACTION
    htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(actions));

    /* Everything about it, folded: words, tier, the grant with sources. */
    {
        g_autoptr(HtmxElement) summary_el = HTMX_ELEMENT(htmx_summary_new());
        g_autofree gchar *tier_url = g_strdup_printf("/settings/federation/%s/tier", escaped);
        g_autofree gchar *grant_url = g_strdup_printf("/settings/federation/%s/grant", escaped);
        g_autoptr(HtmxForm) tier_form = clawt_web_form(tier_url);
        g_autoptr(HtmxForm) grant_form = clawt_web_form(grant_url);
        g_autoptr(HtmxDiv) table = htmx_div_new();

        htmx_node_set_text_content(HTMX_NODE(summary_el), "Details and grant");
        htmx_node_add_child(HTMX_NODE(details), HTMX_NODE(summary_el));
        clawt_web_add(details, clawt_web_row("Safety words", clawt_web_member(peer, "safety_words", "?")));
        clawt_web_add(details, clawt_web_row("Fleet id", clawt_web_member(peer, "fleet_id", "?")));
        clawt_web_add(details, clawt_web_row("Endpoint", clawt_web_member(peer, "endpoint",
                                                                          "it dials this fleet")));
        if (clawt_web_member(peer, "error", NULL) != NULL)
            clawt_web_add(details, clawt_web_row("Last error", clawt_web_member(peer, "error", "")));

        clawt_web_add(tier_form, fed_tier_select("Tier", clawt_web_member(peer, "tier", "limited")));
        {
            g_autoptr(HtmxButton) save = clawt_web_button("Set tier", NULL);
            htmx_element_set_attribute(HTMX_ELEMENT(save), "type", "submit");
            clawt_web_add(tier_form, g_steal_pointer(&save));
        }
        clawt_web_form_track(tier_form);
        htmx_node_add_child(HTMX_NODE(details), HTMX_NODE(tier_form));

        {
            g_autoptr(ClawtWebPayload) ask = clawt_web_payload_new();
            clawt_web_payload_set(ask, "alias", alias);
            shown = clawt_web_app_call(app, "federation.peer.show",
                                       clawt_web_payload_take(g_steal_pointer(&ask)));
        }
        grant = clawt_web_member_array(clawt_web_root(shown), "grant");
        htmx_element_add_class(HTMX_ELEMENT(table), "fed-grant");
        for (i = 0; grant != NULL && i < json_array_get_length(grant); i++) {
            JsonObject *f = json_array_get_object_element(grant, i);
            g_autofree gchar *value = g_strdup_printf(
                "%s  \302\267  %s", clawt_web_member(f, "value", ""),
                clawt_web_member_bool(f, "overridden", FALSE) ? "set for this fleet"
                                                              : clawt_web_member(f, "source", ""));
            g_autoptr(HtmxDiv) line = clawt_web_row(clawt_web_member(f, "name", "?"), value);
            htmx_element_set_attribute(HTMX_ELEMENT(line), "title", clawt_web_member(f, "doc", ""));
            clawt_web_add(table, g_steal_pointer(&line));
        }
        htmx_node_add_child(HTMX_NODE(details), HTMX_NODE(table));

        /* A rule that did not apply, and what would make it. */
        problems = clawt_web_member_array(clawt_web_root(shown), "problems");
        for (i = 0; problems != NULL && i < json_array_get_length(problems); i++)
            clawt_web_add(details, clawt_web_notice(
                json_array_get_string_element(problems, i), "info"));

        htmx_element_add_class(HTMX_ELEMENT(grant_form), "fed-grant-editor");
        clawt_web_add(grant_form, clawt_web_field("Change the grant", "change", NULL,
                                                  "field=value, e.g. cap.exec=deny (field= undoes)"));
        {
            g_autoptr(HtmxButton) save = clawt_web_button("Apply", NULL);
            htmx_element_set_attribute(HTMX_ELEMENT(save), "type", "submit");
            clawt_web_add(grant_form, g_steal_pointer(&save));
        }
        htmx_node_add_child(HTMX_NODE(details), HTMX_NODE(grant_form));
    }
    htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(details));
    return HTMX_ELEMENT(g_steal_pointer(&row));
}

static HtmxElement *
federation_content(ClawtWebApp *app, JsonObject *invite, JsonObject *preview,
                   const gchar *invite_text)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(JsonNode) status = clawt_web_app_call(app, "federation.status", NULL);
    JsonObject *s = clawt_web_root(status);
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    guint i;

    if (status == NULL) {
        g_autofree gchar *failure = g_strdup(clawt_web_app_last_error(app));
        clawt_web_add(box, clawt_web_notice(failure, "bad"));
        return HTMX_ELEMENT(g_steal_pointer(&box));
    }
    if (!clawt_web_member_bool(s, "enabled", FALSE)) {
        g_autoptr(HtmxDiv) card = clawt_web_card("Federation is off",
            "Link this fleet with others -- your own on other machines, or "
            "other people's -- over a Cloudflare tunnel, a tailnet, a LAN or a "
            "socket. Every request between fleets is signed.");
        clawt_web_add(clawt_web_card_body(card), clawt_web_text(
            clawt_web_member(s, "hint", ""), "muted"));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
        return HTMX_ELEMENT(g_steal_pointer(&box));
    }

    /* office.peers is superseded: the daemon says so while it has entries. */
    if (clawt_web_member(s, "deprecated", NULL) != NULL) {
        HtmxDiv *notice = clawt_web_notice(clawt_web_member(s, "deprecated", ""), "warn");
        htmx_element_add_class(HTMX_ELEMENT(notice), "fed-deprecated");
        clawt_web_add(box, notice);
    }
    if (invite != NULL)
        clawt_web_add(box, fed_invite_card(invite));
    if (preview != NULL)
        clawt_web_add(box, fed_preview_card(preview, invite_text));

    {
        g_autoptr(HtmxDiv) card = clawt_web_card("This fleet",
            "Read the safety words to whoever accepts your invite.");
        HtmxElement *body = clawt_web_card_body(card);
        clawt_web_add(body, clawt_web_row("Name", clawt_web_member(s, "name", "?")));
        clawt_web_add(body, clawt_web_row("Fleet id", clawt_web_member(s, "fleet_id", "?")));
        clawt_web_add(body, clawt_web_row("Safety words", clawt_web_member(s, "safety_words", "?")));
        clawt_web_add(body, clawt_web_row("Reachable at", clawt_web_member(s, "endpoint",
            "nowhere yet -- set federation.public_url, or join a tailnet")));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        g_autoptr(HtmxDiv) card = clawt_web_card("Invite or accept",
            "An invite is one string to send; accepting one links you after "
            "checking the other fleet is the one that made it.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) make = clawt_web_form("/settings/federation/invite");
        g_autoptr(HtmxForm) read = clawt_web_form("/settings/federation/inspect");

        htmx_element_add_class(HTMX_ELEMENT(make), "fed-invite");
        clawt_web_add(make, fed_tier_select("What the fleet that accepts gets here", "limited"));
        clawt_web_add(make, clawt_web_switch_field("Ask me first", "confirm",
                                                   "Their accept waits for your approval", FALSE));
        clawt_web_add(make, clawt_web_field("Where they reach this fleet", "endpoint",
                                            clawt_web_member(s, "endpoint", NULL),
                                            "https://... or clawtilla://HOST:PORT"));
        clawt_web_add(make, clawt_web_field("Note", "note", NULL, "who it is for (only you see it)"));
        {
            g_autoptr(HtmxButton) go = clawt_web_button("Make invite", "primary");
            htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
            clawt_web_add(make, g_steal_pointer(&go));
        }
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(make));

        clawt_web_add(read, clawt_web_textarea_field("Paste an invite", "invite", NULL, 2));
        {
            g_autoptr(HtmxButton) go = clawt_web_button("Read it", NULL);
            htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
            clawt_web_add(read, g_steal_pointer(&go));
        }
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(read));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        g_autoptr(JsonNode) list = clawt_web_app_call(app, "federation.peer.list", NULL);
        JsonArray *peers = clawt_web_member_array(clawt_web_root(list), "peers");
        g_autoptr(HtmxDiv) card = clawt_web_card("Linked fleets",
            "Each has a tier that presets what it may do here; open one for "
            "its grant and where each value came from.");
        HtmxElement *body = clawt_web_card_body(card);

        if (peers == NULL || json_array_get_length(peers) == 0)
            clawt_web_add(body, clawt_web_empty("No linked fleets",
                "Make an invite above, or accept one. Two daemons you own: "
                "clawtilla federation link."));
        for (i = 0; peers != NULL && i < json_array_get_length(peers); i++)
            clawt_web_add(body, fed_peer_item(app, json_array_get_object_element(peers, i)));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    /* The rules, editable (0.72.0): each refused as it is written if it would not apply. */
    {
        g_autoptr(JsonNode) rules_reply = clawt_web_app_call(app, "federation.rules", NULL);
        JsonArray *rules = clawt_web_member_array(clawt_web_root(rules_reply), "rules");
        g_autoptr(HtmxDiv) card = clawt_web_card("Rules",
            "Applied in order to every fleet a selector matches, after its tier and "
            "before its own overrides -- e.g. tag:client-acme: reach=listed; cap.exec=deny.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxForm) add = clawt_web_form("/settings/federation-rules/add");

        if (rules == NULL || json_array_get_length(rules) == 0)
            clawt_web_add(body, clawt_web_text("No rules: each fleet's tier and overrides decide.",
                                               "muted"));
        for (i = 0; rules != NULL && i < json_array_get_length(rules); i++) {
            const gchar *rule = json_array_get_string_element(rules, i);
            g_autoptr(HtmxForm) remove = clawt_web_form("/settings/federation-rules/remove");
            g_autoptr(HtmxButton) go = clawt_web_button("Remove", NULL);

            htmx_element_add_class(HTMX_ELEMENT(remove), "fed-rule");
            clawt_web_add(remove, clawt_web_text(rule, "mono"));
            /* by its text: its place in the list may be another rule's by then */
            clawt_web_add(remove, clawt_web_hidden("rule", rule));
            {
                g_autofree gchar *occurrence = g_strdup_printf(
                    "%u", clawt_fed_rules_occurrence(rules, i));

                clawt_web_add(remove, clawt_web_hidden("occurrence", occurrence));
            }
            htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
            clawt_web_add(remove, g_steal_pointer(&go));
            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(remove));
        }
        clawt_web_add(add, clawt_web_field("Add a rule", "rule", NULL,
                                           "SELECTOR: field=value; field=value"));
        {
            g_autoptr(HtmxButton) go = clawt_web_button("Add", NULL);
            htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
            clawt_web_add(add, g_steal_pointer(&go));
        }
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(add));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        g_autoptr(JsonNode) audit = clawt_web_app_call(app, "federation.audit",
                                                       json_from_string("{\"limit\":25}", NULL));
        JsonArray *entries = clawt_web_member_array(clawt_web_root(audit), "entries");
        g_autoptr(HtmxDiv) card = clawt_web_card("Activity",
                                                 "Every request between fleets, newest first.");
        HtmxElement *body = clawt_web_card_body(card);

        if (entries == NULL || json_array_get_length(entries) == 0)
            clawt_web_add(body, clawt_web_text("Nothing yet.", "muted"));
        for (i = 0; entries != NULL && i < json_array_get_length(entries); i++) {
            g_autofree gchar *line = clawt_fed_audit_line(json_array_get_object_element(entries, i), now);
            clawt_web_add(body, clawt_web_text(line, "mono small fed-activity"));
        }
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }
    return HTMX_ELEMENT(g_steal_pointer(&box));
}

static HtmxResponse *
on_federation_invite(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    g_autofree gchar *failure = NULL;
    const gchar *note = clawt_web_form_value(request, "note");

    (void)params;
    clawt_web_payload_set(payload, "tier", clawt_web_form_value(request, "tier"));
    clawt_web_payload_set_bool(payload, "confirm", clawt_web_form_value(request, "confirm") != NULL);
    if (note != NULL && *note != '\0')
        clawt_web_payload_set(payload, "note", note);
    if (clawt_web_form_value(request, "endpoint") != NULL
        && *clawt_web_form_value(request, "endpoint") != '\0')
        clawt_web_payload_set(payload, "endpoint", clawt_web_form_value(request, "endpoint"));
    reply = clawt_web_app_call(app, "federation.invite.create",
                               clawt_web_payload_take(g_steal_pointer(&payload)));
    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));
    content = federation_content(app, clawt_web_root(reply), NULL, NULL);
    return settings_response(app, request, "federation", content, failure, failure != NULL);
}

static HtmxResponse *
on_federation_inspect(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    g_autofree gchar *failure = NULL;
    g_autofree gchar *text = g_strstrip(g_strdup(clawt_web_form_value(request, "invite") != NULL
                                                 ? clawt_web_form_value(request, "invite") : ""));

    (void)params;
    clawt_web_payload_set(payload, "invite", text);
    reply = clawt_web_app_call(app, "federation.invite.inspect",
                               clawt_web_payload_take(g_steal_pointer(&payload)));
    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));
    content = federation_content(app, NULL, clawt_web_root(reply), text);
    return settings_response(app, request, "federation", content, failure, failure != NULL);
}

static HtmxResponse *
federation_accepted(ClawtWebApp *app, HtmxRequest *request, JsonNode *reply,
                    const GError *error, gpointer data)
{
    g_autoptr(HtmxElement) content = NULL;
    g_autofree gchar *done = NULL;

    (void)data;

    if (reply != NULL) {
        JsonObject *o = clawt_web_root(reply);

        done = g_strdup_printf("Linked with %s. Check its safety words with its owner: %s.",
                               clawt_web_member(o, "label", clawt_web_member(o, "alias", "?")),
                               clawt_web_member(o, "safety_words", "?"));
    }

    content = federation_content(app, NULL, NULL, NULL);

    return settings_response(app, request, "federation", content,
                             reply != NULL ? done : error->message, reply == NULL);
}

static HtmxResponse *
on_federation_accept(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_auto(GStrv) tags = NULL;
    g_autoptr(GPtrArray) clean = g_ptr_array_new();
    const gchar *tag_text = clawt_web_form_value(request, "tags");
    guint i;

    (void)params;
    clawt_web_payload_set(payload, "invite", clawt_web_form_value(request, "invite"));
    clawt_web_payload_set(payload, "tier", clawt_web_form_value(request, "tier"));
    clawt_web_payload_set(payload, "alias", clawt_web_form_value(request, "alias"));
    tags = g_strsplit_set(tag_text != NULL ? tag_text : "", ", ", -1);
    for (i = 0; tags[i] != NULL; i++)
        if (*tags[i] != '\0')
            g_ptr_array_add(clean, tags[i]);
    g_ptr_array_add(clean, NULL);
    clawt_web_payload_set_list(payload, "tags", (const gchar *const *)clean->pdata);
    /* The other fleet may be a tunnel away: a minute, not the default. */
    return clawt_web_app_call_deferred(
        app, request, "federation.invite.accept",
        clawt_web_payload_take(g_steal_pointer(&payload)), 60,
        federation_accepted, NULL, NULL);
}

/* Every one-press action on a peer, by the last path segment. */
/* Adds or removes one rule, sending the list whole (0.72.0). */
static HtmxResponse *
on_federation_rules(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *verb = clawt_web_param(params, "verb");
    g_autoptr(JsonNode) now = clawt_web_app_call(app, "federation.rules", NULL);
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *said = NULL;
    g_autofree gchar *rule = g_strdup(clawt_web_form_value(request, "rule") != NULL
                                      ? clawt_web_form_value(request, "rule") : "");
    const gchar *nth = clawt_web_form_value(request, "occurrence");
    guint occurrence = nth != NULL ? (guint)g_ascii_strtoull(nth, NULL, 10) : 0;
    gboolean remove = g_strcmp0(verb, "remove") == 0;
    JsonNode *change = NULL;

    /* a rule to remove is compared as it is written */
    if (!remove)
        g_strstrip(rule);

    if (*rule == '\0')
        said = g_strdup("Write a rule first.");
    else
        change = clawt_fed_rules_change(now, remove ? rule : NULL, occurrence,
                                        remove ? NULL : rule, &error);

    if (change != NULL) {
        reply = clawt_web_app_call(app, "federation.rules", change);
        if (reply == NULL)
            said = g_strdup(clawt_web_app_last_error(app));
    } else if (said == NULL) {
        said = g_strdup(error->message);
    }
    content = federation_content(app, NULL, NULL, NULL);
    return settings_response(app, request, "federation", content,
                             said != NULL ? said : "Saved.", said != NULL);
}

static HtmxResponse *
on_federation_peer(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *alias = clawt_web_param(params, "peer");
    g_autofree gchar *verb = clawt_web_param(params, "verb");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    g_autofree gchar *said = NULL;
    const gchar *kind = NULL;

    clawt_web_payload_set(payload, "alias", alias);
    if (g_strcmp0(verb, "ping") == 0) {
        kind = "federation.peer.ping";
    } else if (g_strcmp0(verb, "hide") == 0 || g_strcmp0(verb, "show") == 0) {
        kind = "federation.peer.hide";
        clawt_web_payload_set_bool(payload, "value", g_strcmp0(verb, "hide") == 0);
    } else if (g_strcmp0(verb, "mute") == 0 || g_strcmp0(verb, "unmute") == 0) {
        kind = "federation.peer.mute";
        clawt_web_payload_set_bool(payload, "value", g_strcmp0(verb, "mute") == 0);
    } else if (g_strcmp0(verb, "approve") == 0) {
        kind = "federation.peer.approve";
    } else if (g_strcmp0(verb, "revoke") == 0) {
        kind = "federation.peer.revoke";
    } else if (g_strcmp0(verb, "forget") == 0) {
        kind = "federation.peer.forget";
    } else if (g_strcmp0(verb, "tier") == 0) {
        const gchar *tier = clawt_web_form_value(request, "tier");
        g_autofree gchar *stale = NULL;

        if (tier == NULL)
            said = g_strdup("Nothing changed.");
        else
            stale = clawt_web_form_stale(
                request, federation_content(app, NULL, NULL, NULL));

        if (said != NULL || stale != NULL) {
            clawt_web_payload_free(g_steal_pointer(&payload));
            content = federation_content(app, NULL, NULL, NULL);
            return settings_response(app, request, "federation", content,
                                     said != NULL ? said : stale,
                                     said == NULL);
        }
        kind = "federation.peer.set";
        clawt_web_payload_set(payload, "tier", tier);
    }
    if (g_strcmp0(verb, "grant") == 0) {
        const gchar *change = clawt_web_form_value(request, "change");
        const gchar *eq = change != NULL ? strchr(change, '=') : NULL;
        g_autofree gchar *field = eq != NULL ? g_strstrip(g_strndup(change, eq - change)) : NULL;
        g_autoptr(JsonBuilder) b = json_builder_new();

        clawt_web_payload_free(g_steal_pointer(&payload));
        if (field == NULL) {
            content = federation_content(app, NULL, NULL, NULL);
            return settings_response(app, request, "federation", content,
                                     "Write it as field=value, e.g. cap.exec=deny.", TRUE);
        }
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "alias");
        json_builder_add_string_value(b, alias);
        json_builder_set_member_name(b, "grant");
        json_builder_begin_object(b);
        json_builder_set_member_name(b, field);
        json_builder_add_string_value(b, eq + 1);
        json_builder_end_object(b);
        json_builder_end_object(b);
        reply = clawt_web_app_call(app, "federation.peer.set", json_builder_get_root(b));
    } else if (kind == NULL) {
        clawt_web_payload_free(g_steal_pointer(&payload));
        return clawt_web_redirect(request, "/settings/federation");
    } else {
        reply = clawt_web_app_call(app, kind, clawt_web_payload_take(g_steal_pointer(&payload)));
    }
    if (reply == NULL)
        said = g_strdup(clawt_web_app_last_error(app));
    else if (g_strcmp0(verb, "ping") == 0)
        said = g_strdup_printf("%s answered in %" G_GINT64_FORMAT " ms.", alias,
                               clawt_web_member_int(clawt_web_root(reply), "ms", 0));
    else
        said = g_strdup("Done.");
    content = federation_content(app, NULL, NULL, NULL);
    return settings_response(app, request, "federation", content, said, reply == NULL);
}

/* ── Devices ─────────────────────────────────────────────────────── */

/*
 * The code just issued, large, with its countdown.
 *
 * Drawn only into the response to the button that asked for it -- a
 * reload of the page shows that a code is outstanding and never which,
 * so the code is on screen exactly as long as somebody is looking at
 * the answer to their own request.
 */
/*
 * Whether the code on screen has been used yet, as a small region that
 * asks again every few seconds until it has an answer.
 *
 * The GTK and lrg dialogs learn it from `device.paired`; a settings page
 * here has no event stream of its own, so it asks.  The answer is a
 * device paired since the code was issued (@since, the daemon-side
 * clock is not needed: `created` and @since are both this server's
 * reading of the daemon's replies), or the code no longer being
 * outstanding.  A final answer carries no trigger, so the asking stops.
 */
static HtmxElement *
pairing_status(ClawtWebApp *app, gint64 since)
{
    g_autoptr(HtmxDiv) status = htmx_div_new();
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "device.list", NULL);
    JsonObject *root = clawt_web_root(reply);
    JsonArray *devices = clawt_web_member_array(root, "devices");
    const gchar *paired = NULL;
    guint i;

    htmx_element_add_class(HTMX_ELEMENT(status), "pair-status");

    for (i = 0; devices != NULL && i < json_array_get_length(devices); i++) {
        JsonObject *device = json_array_get_object_element(devices, i);

        if (clawt_web_member_int(device, "created", 0) >= since)
            paired = clawt_web_member(device, "name", "the new device");
    }

    if (paired != NULL) {
        g_autofree gchar *text = g_strdup_printf(
            "Paired %s. It has a token of its own now.", paired);

        clawt_web_add(status, clawt_web_notice(text, "good"));
    } else if (reply != NULL &&
               clawt_web_member_int(root, "pairing_expires_in", 0) <= 0) {
        clawt_web_add(status, clawt_web_text(
            "This code is no longer waiting: it expired, was withdrawn, or "
            "was replaced by a newer one.", "muted"));
    } else {
        g_autofree gchar *url = g_strdup_printf(
            "/settings/devices/pair-status?since=%" G_GINT64_FORMAT, since);

        htmx_element_set_attribute(HTMX_ELEMENT(status), "hx-get", url);
        htmx_element_set_attribute(HTMX_ELEMENT(status), "hx-trigger",
                                   "every 3s");
        htmx_element_set_attribute(HTMX_ELEMENT(status), "hx-swap",
                                   "outerHTML");
        clawt_web_add(status, clawt_web_text(
            "Waiting for the other device\342\200\246", "muted"));
    }

    return HTMX_ELEMENT(g_steal_pointer(&status));
}

static HtmxResponse *
on_device_pair_status(HtmxRequest *request, GHashTable *params,
                      gpointer user_data)
{
    ClawtWebApp *app = user_data;
    const gchar *since = htmx_request_get_query_param(request, "since");
    g_autoptr(HtmxElement) status = NULL;

    (void)params;

    status = pairing_status(app, since != NULL
                                     ? g_ascii_strtoll(since, NULL, 10)
                                     : G_MAXINT64);

    return clawt_web_fragment_response(status);
}

static HtmxElement *
pairing_card(ClawtWebApp *app, JsonObject *pairing)
{
    g_autoptr(HtmxDiv) card = clawt_web_card(
        "Pairing code", "On the other device: Connections, then Pair "
                        "with a code.");
    HtmxElement *body = clawt_web_card_body(card);
    JsonArray *addresses = clawt_web_member_array(pairing, "addresses");
    g_autofree gchar *display = clawt_device_code_display(
        clawt_web_member(pairing, "code", ""));
    gint64 left = clawt_web_member_int(pairing, "expires_in", 0);
    g_autofree gchar *countdown = clawt_device_countdown_text(left);
    g_autofree gchar *seconds = g_strdup_printf("%" G_GINT64_FORMAT, left);
    g_autoptr(HtmxDiv) code = htmx_div_new();
    g_autoptr(HtmxSpan) clock = htmx_span_new();
    guint i;

    htmx_element_add_class(HTMX_ELEMENT(code), "pair-code");
    htmx_element_add_class(HTMX_ELEMENT(code), "mono");
    htmx_node_set_text_content(HTMX_NODE(code), display);
    htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(code));

    {
        g_autoptr(HtmxP) line = htmx_p_new();

        htmx_element_add_class(HTMX_ELEMENT(line), "muted");
        htmx_node_set_text_content(HTMX_NODE(line), "Good once, for ");
        htmx_element_add_class(HTMX_ELEMENT(clock), "pair-countdown");
        htmx_element_set_attribute(HTMX_ELEMENT(clock),
                                   "data-pair-expires-in", seconds);
        htmx_node_set_text_content(HTMX_NODE(clock), countdown);
        htmx_node_add_child(HTMX_NODE(line), HTMX_NODE(clock));
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(line));
    }

    /*
     * The pairing link as a QR code for a phone to scan.  The SVG comes
     * from clawt_qr_render_svg(), whose markup holds numbers and fixed
     * text only -- nothing from the link or any other input reaches it --
     * which is what makes placing it unescaped safe; every other element
     * here is built from the typed classes.  Without libqrencode in this
     * build, the link itself, so it can still be copied to the phone.
     */
    {
        const gchar *uri = clawt_web_member(pairing, "uri", NULL);
        g_autofree gchar *svg = (uri != NULL)
            ? clawt_qr_render_svg(uri, NULL) : NULL;

        if (svg != NULL) {
            g_autoptr(HtmxDiv) qr = htmx_div_new();

            htmx_element_add_class(HTMX_ELEMENT(qr), "pair-qr");
            htmx_element_set_attribute(HTMX_ELEMENT(qr), "title", uri);
            htmx_node_set_html_content(HTMX_NODE(qr), svg);
            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(qr));
        }

        if (uri != NULL) {
            g_autoptr(HtmxP) link = htmx_p_new();

            htmx_element_add_class(HTMX_ELEMENT(link), "pair-link");
            htmx_node_set_text_content(HTMX_NODE(link), uri);
            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(link));
        }
    }

    /*
     * Where to dial, beside what to type: the code is useless without
     * the address, and a daemon with no listener cannot be reached to
     * redeem it at all -- better said here than as a refusal there.
     */
    if (addresses == NULL || json_array_get_length(addresses) == 0)
        clawt_web_add(body, clawt_web_notice(
            "This daemon is not listening on the network, so no other "
            "device can reach it to use this code. Turn on "
            "daemon.tailscale or daemon.tcp_enabled first.", "bad"));

    for (i = 0; addresses != NULL && i < json_array_get_length(addresses);
         i++)
        clawt_web_add(body, clawt_web_row(
            "Address", json_array_get_string_element(addresses, i)));

    {
        g_autoptr(HtmxElement) status = pairing_status(
            app, g_get_real_time() / G_USEC_PER_SEC);

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(status));
    }

    {
        g_autoptr(HtmxDiv) row = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
        clawt_web_add(row, clawt_web_post_button(
            "Withdraw the code", "/settings/devices/pair-cancel", NULL,
            NULL));
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
    }

    return HTMX_ELEMENT(g_steal_pointer(&card));
}

static HtmxElement *
devices_content(ClawtWebApp *app, JsonObject *pairing)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "device.list", NULL);
    JsonObject *root = clawt_web_root(reply);
    JsonArray *devices = clawt_web_member_array(root, "devices");
    gboolean owner = clawt_web_member_bool(root, "owner", FALSE);
    gint64 idle_days = clawt_web_member_int(root, "idle_days", 0);
    gint64 outstanding = clawt_web_member_int(root, "pairing_expires_in", 0);
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    guint i;

    if (reply == NULL) {
        g_autofree gchar *failure =
            g_strdup(clawt_web_app_last_error(app));

        clawt_web_add(box, clawt_web_notice(failure, "bad"));
    }

    if (pairing != NULL)
        clawt_web_add(box, pairing_card(app, pairing));

    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Pair a new device",
            "A six-digit code another device trades for a token of its "
            "own: five minutes, once, and five wrong guesses retire it.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autoptr(HtmxDiv) row = htmx_div_new();

        /*
         * Pairing is the owner's.  Said instead of offering a button
         * whose only answer would be a refusal.
         */
        if (!owner && reply != NULL)
            clawt_web_add(body, clawt_web_notice(
                "This server is connected as a paired device, and only the "
                "daemon's owner can pair or revoke another. It can still "
                "sign itself out.",
                "info"));

        if (pairing == NULL && outstanding > 0) {
            g_autofree gchar *left = clawt_device_countdown_text(outstanding);
            g_autofree gchar *text = g_strdup_printf(
                "A code is waiting to be used (%s left). Asking for a new "
                "one replaces it.", left);

            clawt_web_add(body, clawt_web_text(text, "muted"));
        }

        htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");

        if (owner)
            clawt_web_add(row, clawt_web_post_button(
                "Pair a new device", "/settings/devices/pair", "primary",
                NULL));

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    {
        g_autofree gchar *subtitle = (idle_days > 0)
            ? g_strdup_printf("A device unseen for %" G_GINT64_FORMAT
                              " days stops working by itself "
                              "(daemon.device_idle_days). The daemon's own "
                              "token is never affected.", idle_days)
            : g_strdup("Devices never expire (daemon.device_idle_days: 0). "
                       "The daemon's own token is never affected.");
        g_autoptr(HtmxDiv) card = clawt_web_card("Paired devices", subtitle);
        HtmxElement *body = clawt_web_card_body(card);

        if (devices == NULL || json_array_get_length(devices) == 0)
            clawt_web_add(body, clawt_web_empty(
                "No paired devices",
                "Pair a laptop or phone to give it a token of its own, "
                "which you can revoke without touching anything else."));

        for (i = 0; devices != NULL && i < json_array_get_length(devices);
             i++) {
            JsonObject *device = json_array_get_object_element(devices, i);
            const gchar *id = clawt_web_member(device, "id", "");
            const gchar *name = clawt_web_member(device, "name", id);
            gboolean current = clawt_web_member_bool(device, "current",
                                                     FALSE);
            g_autofree gchar *seen = clawt_device_seen_text(
                clawt_web_member_int(device, "last_seen", 0),
                clawt_web_member_bool(device, "connected", FALSE), now);
            g_autoptr(GDateTime) created = g_date_time_new_from_unix_local(
                clawt_web_member_int(device, "created", 0));
            g_autofree gchar *when = (created != NULL)
                ? g_date_time_format(created, "%Y-%m-%d %H:%M")
                : g_strdup("?");
            g_autofree gchar *detail = g_strdup_printf(
                "%s \302\267 paired %s \302\267 %s", seen, when, id);
            g_autofree gchar *escaped = g_uri_escape_string(id, NULL, FALSE);
            g_autofree gchar *revoke = g_strdup_printf(
                "/settings/devices/%s/revoke", escaped);
            g_autofree gchar *confirm = g_strdup_printf(
                current
                    ? "Sign out %s? It is the device this server is using: "
                      "every page here loses the daemon until it is paired "
                      "again."
                    : "Revoke %s? Its token stops working and anything it "
                      "has connected is closed.", name);
            /*
             * The rule the daemon enforces: the owner revokes any row, a
             * paired device only signs itself out, and the rest get no
             * button to be refused by.
             */
            const gchar *action_label = clawt_device_row_action_label(
                clawt_device_row_action(owner, current));
            g_autoptr(HtmxDiv) row = htmx_div_new();
            g_autoptr(HtmxDiv) head = htmx_div_new();
            g_autoptr(HtmxDiv) actions = htmx_div_new();

            htmx_element_add_class(HTMX_ELEMENT(row), "list-item");
            htmx_element_add_class(HTMX_ELEMENT(head), "list-item-head");

            {
                g_autoptr(HtmxSpan) label = htmx_span_new();

                htmx_element_add_class(HTMX_ELEMENT(label),
                                       "list-item-title");
                htmx_node_set_text_content(HTMX_NODE(label), name);
                htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(label));
            }

            if (current)
                clawt_web_add(head, clawt_web_badge("this device", "info"));

            if (clawt_web_member_bool(device, "connected", FALSE))
                clawt_web_add(head, clawt_web_badge("connected", "good"));

            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(head));
            clawt_web_add(row, clawt_web_text(detail, "small muted"));

            htmx_element_add_class(HTMX_ELEMENT(actions), "btn-row");
            if (action_label != NULL)
                clawt_web_add(actions, clawt_web_post_button(
                    action_label, revoke, "danger", confirm));
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(actions));

            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
        }

        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

static HtmxResponse *
on_device_pair(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *failure = NULL;
    g_autoptr(HtmxElement) content = NULL;

    (void)params;

    reply = clawt_web_app_call(app, "device.pair", NULL);

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = devices_content(app, clawt_web_root(reply));

    return settings_response(app, request, "devices", content, failure,
                             failure != NULL);
}

static HtmxResponse *
on_device_pair_cancel(HtmxRequest *request, GHashTable *params,
                      gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *failure = NULL;
    g_autoptr(HtmxElement) content = NULL;

    (void)params;

    reply = clawt_web_app_call(app, "device.pair_cancel", NULL);

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = devices_content(app, NULL);

    return settings_response(app, request, "devices", content,
                             failure != NULL ? failure
                                             : "Withdrawn. That code no "
                                               "longer works.",
                             failure != NULL);
}

static HtmxResponse *
on_device_revoke(HtmxRequest *request, GHashTable *params,
                 gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *id = clawt_web_param(params, "device");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *failure = NULL;
    g_autoptr(HtmxElement) content = NULL;

    clawt_web_payload_set(payload, "id", id);
    reply = clawt_web_app_call(app, "device.revoke",
                               clawt_web_payload_take(
                                   g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = devices_content(app, NULL);

    return settings_response(app, request, "devices", content,
                             failure != NULL ? failure
                                             : "Revoked. Its token no longer "
                                               "works, and anything it had "
                                               "open was closed.",
                             failure != NULL);
}

/*
 * A port box: empty is the default port, and what is not a port is
 * refused.  Adding a profile read an empty one as 0 and saved that.
 */
static gboolean
read_port(HtmxRequest *request, guint16 *port)
{
    g_autofree gchar *text = g_strdup(clawt_web_form_value(request, "port"));
    guint64 number = CLAWT_DEFAULT_TCP_PORT;

    if (text != NULL && *g_strstrip(text) != '\0' &&
        !g_ascii_string_to_unsigned(text, 10, 1, G_MAXUINT16, &number, NULL))
        return FALSE;

    *port = (guint16)number;

    return TRUE;
}

/* The connections page with one line on it. */
static HtmxResponse *
connections_response(ClawtWebApp *app, HtmxRequest *request,
                     const gchar *text, gboolean bad)
{
    g_autofree gchar *said = g_strdup(text);
    g_autoptr(HtmxElement) content = connections_content(app);

    return settings_response(app, request, "connections", content, said, bad);
}

static const gchar name_is_taken[] =
    "There is already a profile by that name.";

/*
 * Another daemon being dialled for a page: a check, or a pairing.
 *
 * clawt_connection_probe() and clawt_connection_new_paired() block until
 * the far end answers, and a laptop that is asleep answers when its
 * route times out.  On a worker, so that the page asked for is the only
 * one that waits; the answer is drawn back on the server's own context.
 */
typedef struct {
    ClawtWebApp     *app;         /* reffed */
    HtmxRequest     *request;     /* reffed */
    HtmxResponse    *deferred;    /* reffed */
    ClawtConnection *connection;  /* to check; a copy */
    gchar           *name;
    gchar           *host;
    gchar           *code;
    guint16          port;
} DialJob;

static void
dial_job_free(gpointer data)
{
    DialJob *job = data;

    g_object_unref(job->app);
    g_object_unref(job->request);
    g_object_unref(job->deferred);
    g_clear_pointer(&job->connection, clawt_connection_free);
    g_free(job->name);
    g_free(job->host);
    g_free(job->code);
    g_free(job);
}

/* Takes @job, runs @work on it off the loop, and has @done answer. */
static HtmxResponse *
dial_deferred(ClawtWebApp *app, HtmxRequest *request, DialJob *job,
              GTaskThreadFunc work, GAsyncReadyCallback done)
{
    HtmxResponse *deferred = htmx_response_new_deferred();
    g_autoptr(GTask) task = g_task_new(NULL, NULL, done, NULL);

    job->app = g_object_ref(app);
    job->request = g_object_ref(request);
    job->deferred = g_object_ref(deferred);
    g_task_set_task_data(task, job, dial_job_free);
    g_task_run_in_thread(task, work);

    return deferred;
}

static void
pair_worker(GTask *task, gpointer source, gpointer data,
            GCancellable *cancellable)
{
    DialJob *job = data;
    ClawtConnection *fresh;
    GError *error = NULL;

    (void)source;
    (void)cancellable;

    fresh = clawt_connection_new_paired(job->name, job->host, job->port,
                                        FALSE, FALSE, job->code, NULL,
                                        &error);

    if (fresh != NULL)
        g_task_return_pointer(task, fresh,
                              (GDestroyNotify)clawt_connection_free);
    else
        g_task_return_error(task, error);
}

/* Paired: saved, or why it could not be. */
static HtmxResponse *
save_paired(DialJob *job, ClawtConnection *paired, const GError *problem)
{
    g_autoptr(ClawtConnection) fresh = paired;
    g_autofree gchar *path = clawt_connection_list_default_path();
    g_autoptr(GPtrArray) list = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *said = NULL;

    if (fresh == NULL)
        return connections_response(job->app, job->request,
                                    problem->message, TRUE);

    /* Read now, and asked again: the list may have moved meanwhile. */
    list = clawt_connection_list_load(path, &error);

    if (list == NULL)
        return connections_response(job->app, job->request, error->message,
                                    TRUE);

    if (clawt_connection_list_find(list, clawt_connection_get_name(fresh)) !=
        NULL)
        return connections_response(job->app, job->request, name_is_taken,
                                    TRUE);

    said = g_strdup_printf("Paired with %s. Press Connect to use it.",
                           clawt_connection_get_name(fresh));
    g_ptr_array_add(list, g_steal_pointer(&fresh));

    if (!clawt_connection_list_save(path, list, &error)) {
        g_autofree gchar *failure = g_strdup_printf(
            "Paired, but the token could not be saved: %s", error->message);

        return connections_response(job->app, job->request, failure, TRUE);
    }

    return connections_response(job->app, job->request, said, FALSE);
}

static void
on_paired(GObject *source, GAsyncResult *result, gpointer user_data)
{
    DialJob *job = g_task_get_task_data(G_TASK(result));
    g_autoptr(GError) error = NULL;
    ClawtConnection *fresh = g_task_propagate_pointer(G_TASK(result), &error);
    g_autoptr(HtmxResponse) final = save_paired(job, fresh, error);

    (void)source;
    (void)user_data;

    htmx_response_complete(job->deferred, final);
}

/*
 * "Pair with a code": the easy way to add a remote daemon.  The token it
 * produces goes straight into connections.yaml (0600) and is never drawn.
 */
static HtmxResponse *
on_connection_pair(HtmxRequest *request, GHashTable *params,
                   gpointer user_data)
{
    ClawtWebApp *app = user_data;
    const gchar *name = clawt_web_form_value(request, "name");
    const gchar *host = clawt_web_form_value(request, "host");
    const gchar *wanted = (name != NULL && *name != '\0') ? name : host;
    g_autofree gchar *path = clawt_connection_list_default_path();
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) list = clawt_connection_list_load(path, &error);
    DialJob *job;
    guint16 port = 0;

    (void)params;

    if (!read_port(request, &port))
        return connections_response(app, request, "That is not a port.",
                                    TRUE);

    /*
     * Before the code is spent.  A file that cannot be read is not an
     * empty one: saving over it would take every other profile's token.
     */
    if (list == NULL)
        return connections_response(app, request, error->message, TRUE);

    if (wanted != NULL && clawt_connection_list_find(list, wanted) != NULL)
        return connections_response(app, request, name_is_taken, TRUE);

    /* a code works once: not spent on a token that could not be saved */
    if (!clawt_connection_list_check(path, &error))
        return connections_response(app, request, error->message, TRUE);

    job = g_new0(DialJob, 1);
    job->name = g_strdup(name);
    job->host = g_strdup(host);
    job->code = g_strdup(clawt_web_form_value(request, "code"));
    job->port = port;

    return dial_deferred(app, request, job, pair_worker, on_paired);
}

static HtmxResponse *
on_connection_add(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    const gchar *name = clawt_web_form_value(request, "name");
    const gchar *socket_path = clawt_web_form_value(request, "socket");
    const gchar *host = clawt_web_form_value(request, "host");
    const gchar *token = clawt_web_form_value(request, "token");
    g_autofree gchar *path = clawt_connection_list_default_path();
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) list = NULL;
    g_autoptr(HtmxElement) content = NULL;
    ClawtConnection *fresh;
    guint16 port = 0;

    (void)params;

    if (name == NULL || *name == '\0') {
        content = connections_content(app);

        return settings_response(app, request, "connections", content,
                                 "It needs a name.", TRUE);
    }

    if (!read_port(request, &port))
        return connections_response(app, request, "That is not a port.",
                                    TRUE);

    /* Unreadable is not empty: a save would take the others' tokens. */
    list = clawt_connection_list_load(path, &error);

    if (list == NULL)
        return connections_response(app, request, error->message, TRUE);

    /*
     * A name is how a profile is picked, by Connect and by Forget, and
     * both take the first match: a second one would be listed and never
     * reached (VENTURE #1002).
     */
    if (clawt_connection_list_find(list, name) != NULL)
        return connections_response(app, request, name_is_taken, TRUE);

    if (socket_path != NULL && *socket_path != '\0') {
        fresh = clawt_connection_new_local(name, socket_path);
    } else if (host != NULL && *host != '\0') {
        fresh = clawt_connection_new_remote(
            name, host, port,
            (token != NULL && *token != '\0') ? token : NULL);
    } else {
        content = connections_content(app);

        return settings_response(app, request, "connections", content,
                                 "Give it a socket path or a host.", TRUE);
    }

    g_ptr_array_add(list, fresh);

    if (!clawt_connection_list_save(path, list, &error)) {
        g_autofree gchar *failure = g_strdup(error->message);

        content = connections_content(app);

        return settings_response(app, request, "connections", content,
                                 failure, TRUE);
    }

    content = connections_content(app);

    return settings_response(app, request, "connections", content,
                             "Saved.", FALSE);
}

static HtmxResponse *
on_connection_use(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "connection");
    g_autofree gchar *path = clawt_connection_list_default_path();
    g_autoptr(GPtrArray) list = clawt_connection_list_load(path, NULL);
    g_autoptr(GError) error = NULL;
    ClawtConnection *chosen;
    g_autoptr(HtmxElement) content = NULL;

    chosen = (list != NULL) ? clawt_connection_list_find(list, name) : NULL;

    if (chosen == NULL) {
        content = connections_content(app);

        return settings_response(app, request, "connections", content,
                                 "There is no profile by that name.", TRUE);
    }

    if (!clawt_web_app_switch(app, chosen, &error)) {
        g_autofree gchar *failure = g_strdup(error->message);

        content = connections_content(app);

        return settings_response(app, request, "connections", content,
                                 failure, TRUE);
    }

    /*
     * Back to the fleet rather than staying here: everything the browser
     * was showing belonged to the previous daemon, and agent ids are
     * per-daemon.
     */
    return clawt_web_redirect(request, "/");
}

static HtmxResponse *
on_connection_forget(HtmxRequest *request, GHashTable *params,
                     gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "connection");
    g_autofree gchar *path = clawt_connection_list_default_path();
    g_autoptr(GPtrArray) list = clawt_connection_list_load(path, NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(HtmxElement) content = NULL;
    guint i;

    for (i = 0; list != NULL && i < list->len; i++) {
        ClawtConnection *connection = g_ptr_array_index(list, i);

        if (g_strcmp0(clawt_connection_get_name(connection), name) != 0)
            continue;

        g_ptr_array_remove_index(list, i);
        break;
    }

    /* "Forgotten" about a file that could not be read would be untrue */
    if (list == NULL ? !clawt_connection_list_check(path, &error)
                     : !clawt_connection_list_save(path, list, &error)) {
        g_autofree gchar *failure = g_strdup(error->message);

        content = connections_content(app);

        return settings_response(app, request, "connections", content,
                                 failure, TRUE);
    }

    content = connections_content(app);

    return settings_response(app, request, "connections", content,
                             "Forgotten. The daemon itself is untouched.",
                             FALSE);
}

static void
probe_worker(GTask *task, gpointer source, gpointer data,
             GCancellable *cancellable)
{
    DialJob *job = data;

    (void)source;
    (void)cancellable;

    g_task_return_pointer(task, clawt_connection_probe(job->connection),
                          (GDestroyNotify)clawt_connection_status_free);
}

static void
on_probed(GObject *source, GAsyncResult *result, gpointer user_data)
{
    DialJob *job = g_task_get_task_data(G_TASK(result));
    ClawtConnectionStatus *status = g_task_propagate_pointer(G_TASK(result),
                                                             NULL);
    gboolean bad = status->reach != CLAWT_REACH_REACHABLE;
    g_autofree gchar *notice = NULL;
    g_autoptr(HtmxResponse) final = NULL;

    (void)source;
    (void)user_data;

    notice = !bad
        ? g_strdup_printf("%s is reachable: clawtillad %s, %u agent%s.",
                          job->name,
                          status->version != NULL ? status->version : "?",
                          status->agents, status->agents == 1 ? "" : "s")
        : g_strdup_printf("%s is %s. %s", job->name,
                          clawt_reachability_word(status->reach),
                          status->detail != NULL ? status->detail : "");

    /* takes @status */
    clawt_web_app_note_connection_status(job->app, job->name, status);

    final = connections_response(job->app, job->request, notice, bad);
    htmx_response_complete(job->deferred, final);
}

/*
 * One connection, because a reader asked about one.  Probing the whole
 * list here would put every saved daemon's timeout in front of this page,
 * including the ones nobody is thinking about.
 */
static HtmxResponse *
on_connection_check(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "connection");
    g_autofree gchar *path = clawt_connection_list_default_path();
    g_autoptr(GPtrArray) list = clawt_connection_list_load(path, NULL);
    ClawtConnection *found = clawt_connection_list_find(list, name);
    DialJob *job;

    if (found == NULL)
        return connections_response(app, request,
                                    "There is no profile by that name.",
                                    TRUE);

    job = g_new0(DialJob, 1);
    job->connection = clawt_connection_copy(found);
    job->name = g_steal_pointer(&name);

    return dial_deferred(app, request, job, probe_worker, on_probed);
}

/* ── Routes ──────────────────────────────────────────────────────── */

static HtmxResponse *
on_settings_index(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    (void)params;
    (void)user_data;

    return clawt_web_redirect(request, "/settings/images");
}

/*
 * Holding the fleet.
 *
 * Two buttons rather than one toggle: a control labelled "Pause" while
 * the fleet is already held is a control whose label is the opposite of
 * the truth, and the state above them is what says which one to press.
 *
 * The whole page is about the difference between a hold and a stop,
 * because that difference is the only thing somebody needs to know
 * before pressing it -- and "pause" carries the wrong promise in most
 * software, so an operator who thinks it kills work will not use it.
 */
static HtmxElement *
fleet_content(ClawtWebApp *app)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "control.status",
                                                   NULL);
    JsonObject *hold = clawt_web_member_object(clawt_web_root(reply), "hold");
    gboolean held = hold != NULL &&
                    clawt_web_member_bool(hold, "held", FALSE);
    g_autoptr(HtmxDiv) card = clawt_web_card("Hold", NULL);
    HtmxElement *body = clawt_web_card_body(card);

    {
        /* The one spelling (clawt_hold_state_line(), VENTURE #448). */
        g_autofree gchar *text = clawt_hold_state_line(held ? hold : NULL);

        clawt_web_add(body, clawt_web_row("State", text));
    }

    clawt_web_add(body, clawt_web_row(
        "What a hold does",
        "Stops delivery and leaves every process alive. The turn that is "
        "running finishes; nothing new starts; queued work stays queued. "
        "It survives a restart, and what was running comes back."));

    {
        g_autoptr(HtmxForm) form = clawt_web_form(
            held ? "/settings/fleet/resume" : "/settings/fleet/pause");
        g_autoptr(HtmxButton) button = clawt_web_button(
            held ? "Resume the fleet" : "Hold the fleet",
            held ? "primary" : "danger");

        htmx_element_set_attribute(HTMX_ELEMENT(button), "type", "submit");
        clawt_web_add(form, g_steal_pointer(&button));
        clawt_web_add(body, g_steal_pointer(&form));
    }

    clawt_web_add(box, g_steal_pointer(&card));

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

static HtmxResponse *
on_fleet_hold(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    gboolean pausing = strstr(htmx_request_get_path(request),
                              "/pause") != NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *failure = NULL;
    g_autoptr(HtmxElement) content = NULL;

    (void)params;

    reply = clawt_web_app_call(app,
                               pausing ? "control.pause" : "control.resume",
                               NULL);

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = fleet_content(app);

    return settings_response(app, request, "fleet", content, failure, TRUE);
}

/*
 * The acknowledgement check, chosen from libclawt's walk of the model
 * catalogue -- "Off" first -- so this list is the GTK and libregnum
 * pages' list.  A model written into the file by hand is kept as an
 * option by clawt_web_select_field(), so saving this form untouched
 * cannot quietly turn it off.
 */
static HtmxElement *
orchestration_content(ClawtWebApp *app)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "orchestration.get",
                                                   NULL);
    const gchar *current = clawt_web_member(clawt_web_root(reply),
                                            "ack_check_model", "");
    g_autoptr(HtmxDiv) card = clawt_web_card("Acknowledgement check", NULL);
    HtmxElement *body = clawt_web_card_body(card);
    g_autoptr(GPtrArray) values = g_ptr_array_new();
    g_autoptr(GPtrArray) labels = g_ptr_array_new();
    guint i;

    clawt_web_add(body, clawt_web_row(
        "What it does",
        "When one agent answers another with only an acknowledgement -- "
        "\"thanks, noted\" -- waking the agent that asked costs it a whole "
        "turn. With a model chosen here, a short answer from a turn that did "
        "nothing else is put to that model first. Only a plain ACK skips the "
        "wake; anything else, a failure, or no verdict within 8 seconds wakes "
        "the sender as before. A skipped answer stays in the room marked "
        "\"acknowledged (no wake)\", and the sender is told about it on its "
        "next turn. Off by default."));

    for (i = 0; i < clawt_ack_check_model_count(); i++) {
        g_ptr_array_add(values, (gpointer)clawt_ack_check_model_nth_value(i));
        g_ptr_array_add(labels, (gpointer)clawt_ack_check_model_nth_label(i));
    }
    g_ptr_array_add(values, NULL);
    g_ptr_array_add(labels, NULL);

    {
        g_autoptr(HtmxForm) form = clawt_web_form("/settings/orchestration");
        g_autoptr(HtmxButton) button = clawt_web_button("Save", "primary");

        clawt_web_add(form, clawt_web_select_field(
            "Model", "ack_check_model",
            (const gchar *const *)values->pdata,
            (const gchar *const *)labels->pdata,
            current));
        htmx_element_set_attribute(HTMX_ELEMENT(button), "type", "submit");
        clawt_web_add(form, g_steal_pointer(&button));
        clawt_web_form_track(form);
        clawt_web_add(body, g_steal_pointer(&form));
    }

    clawt_web_add(box, g_steal_pointer(&card));

    /*
     * The tree budget: one number, said in what it does to a fleet, with
     * the two exemptions that make it safe -- answers, and a delegator's
     * owed follow-up.
     */
    {
        g_autoptr(HtmxDiv) tree = clawt_web_card(
            "Message budget per task tree", NULL);
        HtmxElement *tree_body = clawt_web_card_body(tree);
        g_autoptr(HtmxForm) form = clawt_web_form("/settings/orchestration");
        g_autoptr(HtmxButton) button = clawt_web_button("Save", "primary");
        g_autofree gchar *budget = g_strdup_printf("%" G_GINT64_FORMAT,
            clawt_web_member_int(clawt_web_root(reply),
                                 "tree_message_budget", 0));

        clawt_web_add(tree_body, clawt_web_row(
            "What it does",
            "A task tree is a delegated task and everything handed on from "
            "it. The hop limit stops a chain going too deep; this stops one "
            "going too wide. It counts the messages agents in one tree send "
            "each other -- one per call, however many teammates it reaches "
            "-- and starts again whenever any task in the tree finishes. At "
            "the limit those agents can still answer and finish their own "
            "work, but are not offered the tools to message each other, and "
            "you get one alert naming the tree. Answers are never counted. "
            "0 turns it off."));
        clawt_web_add(form, clawt_web_field(
            "Requests between settlements", "tree_message_budget", budget,
            "60"));
        htmx_element_set_attribute(HTMX_ELEMENT(button), "type", "submit");
        clawt_web_add(form, g_steal_pointer(&button));
        clawt_web_form_track(form);
        clawt_web_add(tree_body, g_steal_pointer(&form));
        clawt_web_add(box, g_steal_pointer(&tree));
    }

    /* Rounds, one form per group room. */
    {
        g_autoptr(HtmxDiv) rounds = clawt_web_card("Rounds in group rooms",
                                                   NULL);
        HtmxElement *rounds_body = clawt_web_card_body(rounds);
        JsonArray *rooms = clawt_web_member_array(clawt_web_root(reply),
                                                  "rooms");

        clawt_web_add(rounds_body, clawt_web_row(
            "What it does",
            "A round starts at each message from you, a routine or a "
            "trigger. Every member that answers starts a thread, and an "
            "@mention in a reply carries it on. Within one thread a member "
            "answers once -- naming somebody who already has is kept in the "
            "room, marked as not delivered, with the reason -- and a thread "
            "stops after this many replies. The hop count starts again each "
            "round, so a standup no longer reaches the hop limit by itself. "
            "0 removes the cap."));

        if (rooms == NULL || json_array_get_length(rooms) == 0)
            clawt_web_add(rounds_body, clawt_web_empty(
                "No group rooms yet",
                "A room with three or more members appears here."));

        for (i = 0; rooms != NULL && i < json_array_get_length(rooms); i++) {
            JsonObject *room = json_array_get_object_element(rooms, i);
            const gchar *id = clawt_web_member(room, "id", "");
            const gchar *name = clawt_web_member(room, "name", id);
            gint64 round = clawt_web_member_int(room, "round", 0);
            g_autoptr(HtmxForm) form = clawt_web_form(
                "/settings/orchestration/room");
            g_autoptr(HtmxButton) button = clawt_web_button("Save",
                                                            "primary");
            g_autofree gchar *chain = g_strdup_printf("%" G_GINT64_FORMAT,
                clawt_web_member_int(room, "max_chain", 0));
            g_autofree gchar *label = (round > 0)
                ? g_strdup_printf("%s \xe2\x80\x94 replies per thread "
                                  "(round %" G_GINT64_FORMAT " now)",
                                  name, round)
                : g_strdup_printf("%s \xe2\x80\x94 replies per thread",
                                  name);

            clawt_web_add(form, clawt_web_hidden("room", id));
            clawt_web_add(form, clawt_web_field(label, "max_chain", chain,
                                                "3"));
            htmx_element_set_attribute(HTMX_ELEMENT(button), "type",
                                       "submit");
            clawt_web_add(form, g_steal_pointer(&button));
            clawt_web_form_track(form);
            clawt_web_add(rounds_body, g_steal_pointer(&form));
        }

        clawt_web_add(box, g_steal_pointer(&rounds));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

/*
 * A whole number from a form field, or -1 when it is not one -- refused
 * here, naming the field, rather than sent for the daemon to refuse.
 */
static gint64
form_number(HtmxRequest *request, const gchar *name)
{
    const gchar *text = clawt_web_form_value(request, name);
    g_autofree gchar *trimmed = NULL;
    gint64 value = 0;

    if (text == NULL)
        return -1;

    trimmed = g_strstrip(g_strdup(text));

    if (*trimmed == '\0' ||
        !g_ascii_string_to_signed(trimmed, 10, 0, G_MAXINT32, &value, NULL))
        return -1;

    return value;
}

static HtmxResponse *
on_orchestration_room_save(HtmxRequest *request, GHashTable *params,
                           gpointer user_data)
{
    ClawtWebApp *app = user_data;
    const gchar *room = clawt_web_form_value(request, "room");
    gint64 chain = form_number(request, "max_chain");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    g_autofree gchar *failure = NULL;
    g_autofree gchar *said = NULL;
    HtmxResponse *stale;

    (void)params;

    if (!clawt_web_form_moved(request, "max_chain"))
        return settings_unchanged(app, request, "orchestration",
                                  orchestration_content);

    stale = settings_stale(app, request, "orchestration",
                           orchestration_content);

    if (stale != NULL)
        return stale;

    if (room == NULL || chain < 0 || chain > 100) {
        content = orchestration_content(app);
        return settings_response(app, request, "orchestration", content,
                                 "Replies per thread is a whole number from "
                                 "0 (no cap) to 100.", TRUE);
    }

    clawt_web_payload_set(payload, "room", room);
    clawt_web_payload_set_int(payload, "max_chain", chain);
    reply = clawt_web_app_call(app, "room.set",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = orchestration_content(app);

    if (failure != NULL)
        return settings_response(app, request, "orchestration", content,
                                 failure, TRUE);

    said = (chain == 0)
        ? g_strdup_printf("Threads in %s are no longer capped; each member "
                          "still answers once per thread.", room)
        : g_strdup_printf("A thread in %s now stops after %" G_GINT64_FORMAT
                          " repl%s.", room, chain, chain == 1 ? "y" : "ies");

    return settings_response(app, request, "orchestration", content, said,
                             FALSE);
}

static HtmxResponse *
on_orchestration_save(HtmxRequest *request, GHashTable *params,
                      gpointer user_data)
{
    ClawtWebApp *app = user_data;
    const gchar *value = clawt_web_form_value(request, "ack_check_model");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    g_autofree gchar *failure = NULL;
    HtmxResponse *stale;

    (void)params;

    if (value == NULL &&
        clawt_web_form_value(request, "tree_message_budget") == NULL)
        return settings_unchanged(app, request, "orchestration",
                                  orchestration_content);

    stale = settings_stale(app, request, "orchestration",
                           orchestration_content);

    if (stale != NULL)
        return stale;

    /*
     * Two forms post here: the model's and the tree budget's.  Each
     * sends only its own field, and the daemon takes either alone.
     */
    if (clawt_web_form_value(request, "tree_message_budget") != NULL) {
        gint64 budget = form_number(request, "tree_message_budget");
        g_autofree gchar *said = NULL;

        if (budget < 0 || budget > 10000) {
            content = orchestration_content(app);
            return settings_response(app, request, "orchestration", content,
                                     "The tree budget is a whole number "
                                     "from 0 (no budget) to 10000.", TRUE);
        }

        clawt_web_payload_set_int(payload, "tree_message_budget", budget);
        reply = clawt_web_app_call(app, "orchestration.set",
            clawt_web_payload_take(g_steal_pointer(&payload)));

        if (reply == NULL)
            failure = g_strdup(clawt_web_app_last_error(app));

        content = orchestration_content(app);

        if (failure != NULL)
            return settings_response(app, request, "orchestration", content,
                                     failure, TRUE);

        said = (budget == 0)
            ? g_strdup("Task trees have no message budget now.")
            : g_strdup_printf("Each task tree may send %" G_GINT64_FORMAT
                              " requests between settlements.", budget);

        return settings_response(app, request, "orchestration", content,
                                 said, FALSE);
    }

    clawt_web_payload_set(payload, "ack_check_model", value);
    reply = clawt_web_app_call(app, "orchestration.set",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = orchestration_content(app);

    if (failure != NULL)
        return settings_response(app, request, "orchestration", content,
                                 failure, TRUE);

    return settings_response(app, request, "orchestration", content,
                             (*value == '\0')
                                 ? "Acknowledgement check off."
                                 : "Acknowledgement check saved.", FALSE);
}

static HtmxResponse *
on_settings_page(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *slug = clawt_web_param(params, "page");
    g_autoptr(HtmxElement) content = NULL;

    if (g_strcmp0(slug, "fleet") == 0)
        content = fleet_content(app);
    else if (g_strcmp0(slug, "images") == 0)
        content = images_content(app);
    else if (g_strcmp0(slug, "teams") == 0)
        content = teams_content(app);
    else if (g_strcmp0(slug, "projects") == 0)
        content = projects_content(app);
    else if (g_strcmp0(slug, "history") == 0)
        content = history_content(app, NULL);
    else if (g_strcmp0(slug, "pack") == 0)
        content = pack_content(NULL);
    else if (g_strcmp0(slug, "folders") == 0)
        content = folders_content(app);
    else if (g_strcmp0(slug, "spending") == 0)
        content = spending_content(app, request);
    else if (g_strcmp0(slug, "orchestration") == 0)
        content = orchestration_content(app);
    else if (g_strcmp0(slug, "integrations") == 0)
        content = integrations_content(app);
    else if (g_strcmp0(slug, "connectors") == 0)
        content = connectors_content(app);
    else if (g_strcmp0(slug, "appearance") == 0)
        content = appearance_content(request);
    else if (g_strcmp0(slug, "connections") == 0)
        content = connections_content(app);
    else if (g_strcmp0(slug, "devices") == 0)
        content = devices_content(app, NULL);
    else if (g_strcmp0(slug, "federation") == 0)
        content = federation_content(app, NULL, NULL, NULL);
    else
        return clawt_web_redirect(request, "/settings/fleet");

    return settings_response(app, request, slug, content, NULL, FALSE);
}

/*
 * One handler for the many one-frame actions on these pages.
 *
 * They differ in the frame, the payload key and what they say afterwards.
 * A handler each would be a dozen near-identical functions, and the one
 * that forgot to report the daemon's refusal would be the one nobody
 * pressed until it mattered.
 */
typedef struct {
    ClawtWebApp *app;
    const gchar *kind;
    const gchar *param;     /* which path parameter carries the subject */
    const gchar *member;    /* what the daemon calls it */
    const gchar *page;
    const gchar *done;
} SettingsAction;

static HtmxResponse *
on_settings_action(HtmxRequest *request, GHashTable *params,
                   gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    g_autofree gchar *told = NULL;
    SettingsAction *action = user_data;
    g_autofree gchar *subject = clawt_web_param(params, action->param);
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;

    clawt_web_payload_set(payload, action->member, subject);

    reply = clawt_web_app_call(action->app, action->kind,
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(action->app));
    else if (g_strcmp0(action->kind, "integration.notify_test") == 0)
        told = clawt_notify_test_text(reply);

    if (g_strcmp0(action->page, "images") == 0)
        content = images_content(action->app);
    else if (g_strcmp0(action->page, "teams") == 0)
        content = teams_content(action->app);
    else if (g_strcmp0(action->page, "projects") == 0)
        content = projects_content(action->app);
    else if (g_strcmp0(action->page, "integrations") == 0)
        content = integrations_content(action->app);
    else
        content = connectors_content(action->app);

    if (failure != NULL)
        return settings_response(action->app, request, action->page, content,
                                 failure, TRUE);

    return settings_response(action->app, request, action->page, content,
                             told != NULL ? told : action->done, FALSE);
}

/*
 * Serve on or off: a JSON boolean, which the generic action cannot send.
 * Answered once tailscaled agrees, so the page drawn after it says where
 * the dashboard is served or why it is not.
 */
static HtmxResponse *
on_broker_serve(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *failure = NULL;
    g_autofree gchar *want = clawt_web_param(params, "want");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    gboolean on = g_strcmp0(want, "on") == 0;

    clawt_web_payload_set_bool(payload, "enabled", on);
    reply = clawt_web_app_call(app, "broker.serve",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = connectors_content(app);

    return settings_response(app, request, "connectors", content,
                             failure != NULL ? failure
                             : on ? "Serving on the tailnet."
                                  : "No longer served on the tailnet.",
                             failure != NULL);
}

/* Check now: the agent and label from the path, a poll, the page again. */
static HtmxResponse *
on_inbox_check(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *failure = NULL;
    g_autofree gchar *agent = clawt_web_param(params, "agent");
    g_autofree gchar *label = clawt_web_param(params, "label");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;

    clawt_web_payload_set(payload, "agent", agent);
    clawt_web_payload_set(payload, "label", label);
    reply = clawt_web_app_call(app, "inbox.check",
                               clawt_web_payload_take(g_steal_pointer(&payload)));
    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = connectors_content(app);
    return settings_response(app, request, "connectors", content,
                             failure != NULL ? failure : "Checking.",
                             failure != NULL);
}

/*
 * What a revocation did, in the daemon's own words where it has some:
 * told the provider, or only forgotten here -- somebody who believes a
 * token is dead and finds it working months later was misled by this.
 */
static gchar *
revoked_text(JsonNode *reply)
{
    JsonObject *root = clawt_web_root(reply);
    const gchar *note = clawt_web_member(root, "note", NULL);

    if (clawt_web_member_bool(root, "told_provider", FALSE))
        return g_strdup("Revoked, and the provider was told.");

    if (note != NULL)
        return g_strdup_printf("Forgotten here: %s.", note);

    return g_strdup("Forgotten here. The provider was not told.");
}

static JsonNode *
revoke_connector(ClawtWebApp *app, const gchar *name)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();

    clawt_web_payload_set(payload, "name", name);

    return clawt_web_app_call(app, "connector.revoke",
                              clawt_web_payload_take(
                                  g_steal_pointer(&payload)));
}

static HtmxResponse *
on_connector_revoke(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "connector");
    g_autoptr(JsonNode) reply = revoke_connector(app, name);
    g_autofree gchar *said = (reply != NULL)
        ? revoked_text(reply) : g_strdup(clawt_web_app_last_error(app));
    g_autoptr(HtmxElement) content = connectors_content(app);

    return settings_response(app, request, "connectors", content, said,
                             reply == NULL);
}

/*
 * The credential first, as every other client does it.  Removing the
 * integration alone would strand a live credential under a name nothing
 * refers to any more; and the removal goes ahead whichever way the
 * revocation went, saying so when it failed.
 */
static HtmxResponse *
on_connector_remove(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "connector");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) revoked = revoke_connector(app, name);
    g_autofree gchar *credential = (revoked != NULL)
        ? revoked_text(revoked)
        : g_strdup_printf("Its credential could not be revoked: %s",
                          clawt_web_app_last_error(app));
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    g_autofree gchar *said = NULL;

    clawt_web_payload_set(payload, "name", name);
    reply = clawt_web_app_call(app, "integration.remove",
                               clawt_web_payload_take(g_steal_pointer(&payload)));
    said = g_strdup_printf("%s %s", reply != NULL
                           ? "Removed." : clawt_web_app_last_error(app),
                           credential);
    content = connectors_content(app);

    return settings_response(app, request, "connectors", content, said,
                             reply == NULL || revoked == NULL);
}

/* The checks came back, or did not: @data is the integration's name. */
static HtmxResponse *
integration_checked(ClawtWebApp *app, HtmxRequest *request, JsonNode *reply,
                    const GError *error, gpointer data)
{
    JsonArray *checks = clawt_web_member_array(clawt_web_root(reply),
                                               "checks");
    g_autoptr(GString) said = g_string_new(NULL);
    g_autoptr(HtmxElement) content = NULL;
    gboolean bad = FALSE;
    guint i;

    for (i = 0; checks != NULL && i < json_array_get_length(checks); i++) {
        JsonObject *check = json_array_get_object_element(checks, i);
        gboolean ok = clawt_web_member_bool(check, "ok", FALSE);

        g_string_append_printf(said, "%s%s: %s", i > 0 ? "\n" : "",
                               clawt_web_member(check, "id", data),
                               ok ? "it answered."
                                  : clawt_web_member(check, "error",
                                                     "it did not answer."));
        bad = bad || !ok;
    }

    if (error != NULL)
        g_string_assign(said, error->message);
    else if (said->len == 0)
        g_string_assign(said, "Nothing was checked: no agent uses it.");

    bad = bad || error != NULL || checks == NULL ||
          json_array_get_length(checks) == 0;
    content = integrations_content(app);

    return settings_response(app, request, "integrations", content,
                             said->str, bad);
}

/*
 * A check belongs to a binding, not to an instance: one shared by four
 * agents may be reachable for one and not another.  So it is asked as the
 * first agent that has it, which is the one that will notice first.
 */
static HtmxResponse *
on_integration_health(HtmxRequest *request, GHashTable *params,
                      gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "integration");
    g_autoptr(JsonNode) list = clawt_web_app_call(app, "integration.list",
                                                  NULL);
    JsonArray *entries = clawt_web_member_array(clawt_web_root(list),
                                                "integrations");
    JsonArray *agents = NULL;
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    guint i;

    for (i = 0; entries != NULL && i < json_array_get_length(entries); i++) {
        JsonObject *entry = json_array_get_object_element(entries, i);

        if (g_strcmp0(clawt_web_member(entry, "name", ""), name) == 0)
            agents = clawt_web_member_array(entry, "effective_agents");
    }

    if (agents == NULL || json_array_get_length(agents) == 0) {
        g_autofree gchar *failure = (list == NULL)
            ? g_strdup(clawt_web_app_last_error(app))
            : g_strdup("No agent has this yet, so there is nothing to check "
                       "it as.");
        g_autoptr(HtmxElement) content = integrations_content(app);

        return settings_response(app, request, "integrations", content,
                                 failure, TRUE);
    }

    clawt_web_payload_set(payload, "agent",
                          json_array_get_string_element(agents, 0));
    clawt_web_payload_set(payload, "integration", name);

    /* It leaves the machine, for up to ten seconds a check. */
    return clawt_web_app_call_deferred(
        app, request, "integration.health",
        clawt_web_payload_take(g_steal_pointer(&payload)), 60,
        integration_checked, g_strdup(name), g_free);
}

static SettingsAction *
settings_action_new(ClawtWebApp *app, const gchar *kind, const gchar *param,
                    const gchar *member, const gchar *page,
                    const gchar *done)
{
    SettingsAction *action =
        clawt_web_app_keep(app, g_new0(SettingsAction, 1));

    action->app = app;
    action->kind = kind;
    action->param = param;
    action->member = member;
    action->page = page;
    action->done = done;

    return action;
}

static HtmxResponse *
on_image_download(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    ClawtWebApp *app = user_data;
    const gchar *name = clawt_web_form_value(request, "name");
    const gchar *url = clawt_web_form_value(request, "url");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;

    (void)params;

    if (url != NULL && *url != '\0')
        clawt_web_payload_set(payload, "url", url);

    clawt_web_payload_set(payload, "name", name);

    reply = clawt_web_app_call(app, "image.vm_download",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    /*
     * Taken before the content is built. Building it makes calls of its
     * own, and each one replaces the app's last error -- so reporting it
     * afterwards reports whichever read happened last, not the action
     * that failed.
     */
    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = images_content(app);

    if (failure != NULL)
        return settings_response(app, request, "images", content, failure,
                                 TRUE);

    return settings_response(app, request, "images", content,
                             "Downloading. It keeps going if you leave "
                             "this page.", FALSE);
}

static HtmxResponse *
on_team_add(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    ClawtWebApp *app = user_data;
    const gchar *id = clawt_web_form_value(request, "id");
    const gchar *name = clawt_web_form_value(request, "name");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;

    (void)params;

    clawt_web_payload_set(payload, "id", id);
    clawt_web_payload_set(payload, "name", name);

    reply = clawt_web_app_call(app, "team.create",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = teams_content(app);

    if (failure != NULL)
        return settings_response(app, request, "teams", content, failure,
                                 TRUE);

    return settings_response(app, request, "teams", content,
                             "Team created.", FALSE);
}

static HtmxResponse *
on_team_save(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *id = clawt_web_param(params, "team");
    g_autoptr(HtmxElement) content = NULL;
    static const gchar *const keys[] = { "name", "description", "color", "tags" };
    static const gchar *const labels[] = { "Name", "Description", "Colour",
                                           "Tags" };
    g_autoptr(GPtrArray) saved = g_ptr_array_new();
    HtmxResponse *stale = settings_stale(app, request, "teams",
                                         teams_content);
    guint i;

    if (stale != NULL)
        return stale;

    for (i = 0; i < G_N_ELEMENTS(keys); i++) {
        const gchar *value = clawt_web_form_value(request, keys[i]);
        g_autoptr(ClawtWebPayload) payload = NULL;
        g_autoptr(JsonNode) reply = NULL;

        if (value == NULL)
            continue;

        payload = clawt_web_payload_new();
        clawt_web_payload_set(payload, "team", id);
        clawt_web_payload_set(payload, "key", keys[i]);
        clawt_web_payload_set(payload, "value", value);

        reply = clawt_web_app_call(app, "team.set",
                                   clawt_web_payload_take(
                                       g_steal_pointer(&payload)));

        if (reply == NULL) {
            g_autofree gchar *failure = clawt_web_partly_saved(
                clawt_web_app_last_error(app), saved);

            content = teams_content(app);

            return settings_response(app, request, "teams", content, failure,
                                     TRUE);
        }

        g_ptr_array_add(saved, (gpointer)labels[i]);
    }

    if (saved->len == 0)
        return settings_unchanged(app, request, "teams", teams_content);

    content = teams_content(app);

    return settings_response(app, request, "teams", content,
                             "Saved.", FALSE);
}

static HtmxResponse *
on_integration_add(HtmxRequest *request, GHashTable *params,
                   gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    ClawtWebApp *app = user_data;
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;

    (void)params;

    clawt_web_payload_set(payload, "name",
                          clawt_web_form_value(request, "name"));
    clawt_web_payload_set(payload, "type",
                          clawt_web_form_value(request, "type"));

    reply = clawt_web_app_call(app, "integration.add",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = integrations_content(app);

    if (failure != NULL)
        return settings_response(app, request, "integrations", content,
                                 failure, TRUE);

    return settings_response(app, request, "integrations", content,
                             "Added. Fill in its settings on the agent that "
                             "should use it.", FALSE);
}

/*
 * A connector's `directory`, through integration.update like every other
 * connector field.
 */
static HtmxResponse *
on_connector_directory(HtmxRequest *request, GHashTable *params,
                       gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "connector");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    const gchar *mode = clawt_web_form_value(request, "directory");
    HtmxResponse *stale;

    if (mode == NULL)
        return settings_unchanged(app, request, "connectors",
                                  connectors_content);

    stale = settings_stale(app, request, "connectors", connectors_content);

    if (stale != NULL)
        return stale;

    clawt_web_payload_set(payload, "name", name);
    clawt_web_payload_set(payload, "directory", mode);

    reply = clawt_web_app_call(app, "integration.update",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = connectors_content(app);

    if (failure != NULL)
        return settings_response(app, request, "connectors", content,
                                 failure, TRUE);

    return settings_response(app, request, "connectors", content,
                             "Saved. It applies the next time an agent's "
                             "session starts.", FALSE);
}

/*
 * The two thresholds, through connector.settings, which refuses a
 * negative one before writing either.  A field left empty or not a
 * number is not sent, so it keeps its value rather than becoming zero.
 */
static HtmxResponse *
on_connector_directory_thresholds(HtmxRequest *request, GHashTable *params,
                                  gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    ClawtWebApp *app = user_data;
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    const gchar *keys[] = { "directory_min_tools", "directory_min_chars",
                            "max_result_bytes", NULL };
    HtmxResponse *stale = settings_stale(app, request, "connectors",
                                         connectors_content);
    gboolean any = FALSE;
    gsize k;

    (void)params;

    if (stale != NULL)
        return stale;

    for (k = 0; keys[k] != NULL; k++) {
        const gchar *text = clawt_web_form_value(request, keys[k]);
        gint64 value = 0;

        if (text == NULL || *text == '\0')
            continue;

        if (!g_ascii_string_to_signed(text, 10, G_MININT64, G_MAXINT64,
                                      &value, NULL)) {
            content = connectors_content(app);
            return settings_response(app, request, "connectors", content,
                                     "A threshold has to be a whole "
                                     "number.", TRUE);
        }

        clawt_web_payload_set_int(payload, keys[k], value);
        any = TRUE;
    }

    if (!any)
        return settings_unchanged(app, request, "connectors",
                                  connectors_content);

    reply = clawt_web_app_call(app, "connector.settings",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = connectors_content(app);

    if (failure != NULL)
        return settings_response(app, request, "connectors", content,
                                 failure, TRUE);

    return settings_response(app, request, "connectors", content, "Saved.",
                             FALSE);
}

/*
 * A connector's own result budget.  Sent as a JSON integer: a field that
 * is not a whole number is refused here rather than sent, because the
 * daemon would refuse it too and 0 is a real setting (no budget).
 */
static HtmxResponse *
on_connector_budget(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "connector");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    const gchar *text = clawt_web_form_value(request, "max_result_bytes");
    HtmxResponse *stale;
    gint64 value = -1;

    if (text == NULL)
        return settings_unchanged(app, request, "connectors",
                                  connectors_content);

    stale = settings_stale(app, request, "connectors", connectors_content);

    if (stale != NULL)
        return stale;

    if (*text != '\0' &&
        !g_ascii_string_to_signed(text, 10, -1, G_MAXINT64, &value, NULL)) {
        content = connectors_content(app);
        return settings_response(app, request, "connectors", content,
                                 "The budget is a number of bytes, 0 for "
                                 "none, or -1 for the fleet's.", TRUE);
    }

    clawt_web_payload_set(payload, "name", name);
    clawt_web_payload_set_int(payload, "max_result_bytes", value);

    reply = clawt_web_app_call(app, "integration.update",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = connectors_content(app);

    if (failure != NULL)
        return settings_response(app, request, "connectors", content,
                                 failure, TRUE);

    return settings_response(app, request, "connectors", content,
                             "Saved. It applies the next time an agent's "
                             "session starts.", FALSE);
}

/* "Show its apps in chat", when the switch was moved. */
static HtmxResponse *
on_connector_apps(HtmxRequest *request, GHashTable *params,
                  gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "connector");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;

    /* A switch moved by hand is one answer or the other: never stale. */
    if (!clawt_web_form_had(request, "show_apps"))
        return settings_unchanged(app, request, "connectors",
                                  connectors_content);

    clawt_web_payload_set(payload, "name", name);
    clawt_web_payload_set_bool(payload, "show_apps",
                               clawt_web_form_flag(request, "show_apps"));

    reply = clawt_web_app_call(app, "integration.update",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = connectors_content(app);

    if (failure != NULL)
        return settings_response(app, request, "connectors", content,
                                 failure, TRUE);

    return settings_response(app, request, "connectors", content,
                             "Saved. It applies the next time an agent's "
                             "session starts.", FALSE);
}

HtmxResponse *
clawt_web_connectors_problem(ClawtWebApp *app, HtmxRequest *request,
                             const gchar *problem)
{
    /* Copied first: drawing the page asks the daemon, which frees it. */
    g_autofree gchar *said = g_strdup(problem);
    g_autoptr(HtmxElement) content = connectors_content(app);

    return settings_response(app, request, "connectors", content, said, TRUE);
}

static HtmxResponse *
on_connector_add(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    ClawtWebApp *app = user_data;
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;
    const gchar *url = clawt_web_form_value(request, "url");
    const gchar *typed = clawt_web_form_value(request, "name");
    gboolean remote = (url != NULL && *url != '\0');
    g_autofree gchar *name = NULL;
    g_autofree gchar *done = NULL;

    (void)params;

    /* A URL is enough: the name comes from its host, as in every client. */
    name = (typed != NULL && *typed != '\0')
        ? g_strdup(typed)
        : (remote ? clawt_connector_name_for_url(url) : NULL);

    /*
     * A connector is an integration whose type is "connector"; the
     * service goes in `provider`. There is no connector.add frame, and
     * inventing one here would be a second creation path -- which is
     * exactly how validation got skipped for agents before.
     */
    clawt_web_payload_set(payload, "name", name);
    clawt_web_payload_set(payload, "type", "connector");
    clawt_web_payload_set(payload, "provider",
                          clawt_web_form_value(request, "type"));
    clawt_web_payload_set(payload, "scope", "all");
    clawt_web_payload_set(payload, "client_id",
                          clawt_web_form_value(request, "client_id"));
    if (clawt_web_form_value(request, "account") != NULL &&
        *clawt_web_form_value(request, "account") != '\0')
        clawt_web_payload_set(payload, "account",
                              clawt_web_form_value(request, "account"));

    if (remote)
        clawt_web_payload_set(payload, "url", url);

    reply = clawt_web_app_call(app, "integration.add",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    /*
     * A server added by URL is asked how to sign in now -- the person has
     * just asked for it, which is when the network is wanted.  The card
     * then carries the sign-in and where it happens.
     */
    if (failure == NULL && remote) {
        g_autoptr(ClawtWebPayload) ask = clawt_web_payload_new();
        g_autoptr(JsonNode) found = NULL;

        clawt_web_payload_set(ask, "name", name);
        found = clawt_web_app_call(app, "connector.discover",
                                   clawt_web_payload_take(
                                       g_steal_pointer(&ask)));

        if (found != NULL &&
            clawt_web_member_bool(clawt_web_root(found), "sign_in", FALSE)) {
            g_autofree gchar *where = clawt_connector_sign_in_label(
                clawt_web_member(clawt_web_root(found), "auth_server",
                                 NULL));

            done = g_strdup_printf("Added. %s to finish.", where);
        } else {
            g_autofree gchar *note = clawt_connector_no_sign_in_note(found);

            done = g_strconcat("Added. ", note, NULL);
        }
    }

    content = connectors_content(app);

    if (failure != NULL)
        return settings_response(app, request, "connectors", content,
                                 failure, TRUE);

    return settings_response(app, request, "connectors", content,
                             done != NULL ? done
                             : "Added. Authorize it to get a credential.",
                             FALSE);
}

/*
 * Starting an authorization is two frames on purpose.
 *
 * `connector.begin` answers as soon as there is a code to show, and
 * `connector.await` is the one that waits -- a device code is good for
 * fifteen minutes, and deferring the whole thing would mean showing the
 * person nothing until it was over.
 */
static HtmxResponse *
on_connector_authorize(HtmxRequest *request, GHashTable *params,
                       gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *name = clawt_web_param(params, "connector");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxDiv) box = htmx_div_new();
    JsonObject *root;

    (void)request;

    clawt_web_payload_set(payload, "name", name);

    reply = clawt_web_app_call(app, "connector.begin",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL) {
        g_autofree gchar *failure = g_strdup(clawt_web_app_last_error(app));
        g_autoptr(HtmxElement) content = connectors_content(app);

        return settings_response(app, request, "connectors", content, failure,
                                 TRUE);
    }

    root = clawt_web_root(reply);

    {
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Authorize", "Finish this in the service's own window.");
        HtmxElement *body = clawt_web_card_body(card);
        /*
         * The members connector.begin sends.  This read `url`, which it
         * has never sent, so neither flow ever showed the page to open:
         * a browser flow's link is `authorize_url`, a device flow's page
         * is `verification_uri` (with the code filled in, when the
         * provider offers it, as `verification_uri_complete`).
         */
        const gchar *url = clawt_web_member(root, "authorize_url", NULL);
        const gchar *code = clawt_web_member(root, "user_code", NULL);
        const gchar *flow = clawt_web_member(root, "flow", NULL);
        const gchar *server = clawt_web_member(root, "auth_server", NULL);

        if (url == NULL)
            url = clawt_web_member(root, "verification_uri_complete", NULL);

        if (url == NULL)
            url = clawt_web_member(root, "verification_uri", NULL);

        /* Where, before the link: what the address bar is checked against. */
        if (server != NULL) {
            g_autofree gchar *where = clawt_connector_sign_in_label(server);

            clawt_web_add(body, clawt_web_row(where, server));
        }

        if (code != NULL)
            clawt_web_add(body, clawt_web_row("Code", code));

        if (url != NULL) {
            g_autoptr(HtmxA) link = htmx_a_new_with_href(url);

            htmx_element_add_class(HTMX_ELEMENT(link), "btn");
            htmx_element_add_class(HTMX_ELEMENT(link), "btn-primary");
            htmx_element_set_attribute(HTMX_ELEMENT(link), "target",
                                       "_blank");
            htmx_element_set_attribute(HTMX_ELEMENT(link), "rel",
                                       "noopener noreferrer");
            htmx_node_set_text_content(HTMX_NODE(link), "Open the service");
            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(link));
        }

        if (flow != NULL) {
            g_autofree gchar *escaped = g_uri_escape_string(flow, NULL,
                                                            FALSE);
            g_autofree gchar *await = g_strdup_printf(
                "/settings/connectors/%s/await", escaped);
            g_autoptr(HtmxDiv) row = htmx_div_new();

            htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
            clawt_web_add(row, clawt_web_post_button(
                "I have finished", await, "default", NULL));
            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
        }

        clawt_web_add(body, clawt_web_text(
            "A poll for a code nobody has typed yet is answered with 400 "
            "and 'authorization pending'. That is the normal case, not a "
            "failure.", "small muted"));

        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(card));
    }

    return settings_response(app, request, "connectors", HTMX_ELEMENT(box), NULL,
                             FALSE);
}

static HtmxResponse *
connector_answered(ClawtWebApp *app, HtmxRequest *request, JsonNode *reply,
                   const GError *error, gpointer data)
{
    g_autoptr(HtmxElement) content = connectors_content(app);

    (void)reply;
    (void)data;

    return settings_response(app, request, "connectors", content,
                             error != NULL ? error->message : "Authorized.",
                             error != NULL);
}

static HtmxResponse *
on_connector_await(HtmxRequest *request, GHashTable *params,
                   gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *flow = clawt_web_param(params, "connector");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();

    clawt_web_payload_set(payload, "flow", flow);

    /* As long as a device code is good for, as the GTK client waits. */
    return clawt_web_app_call_deferred(
        app, request, "connector.await",
        clawt_web_payload_take(g_steal_pointer(&payload)), 900,
        connector_answered, NULL, NULL);
}

/*
 * Writes one appearance cookie.
 *
 * An empty value clears it with Max-Age=0 rather than storing "", so
 * that "follow the browser" is the *absence* of a setting rather than a
 * setting whose value happens to be empty. The renderer emits no rule
 * for an absent one, which is what makes following keep following.
 */
static void
set_look_cookie(HtmxResponse *response, const gchar *name, const gchar *value)
{
    g_autofree gchar *cookie = NULL;

    if (value == NULL || *value == '\0') {
        cookie = g_strdup_printf("%s=; Path=/; Max-Age=0; SameSite=Lax",
                                 name);
    } else {
        g_autofree gchar *escaped = g_uri_escape_string(value, NULL, FALSE);

        /*
         * A year, and SameSite=Lax. There is nothing secret in these --
         * they say light, or a font name -- but a cookie another site
         * can cause to be sent is a cookie worth not having.
         */
        cookie = g_strdup_printf(
            "%s=%s; Path=/; Max-Age=31536000; SameSite=Lax", name, escaped);
    }

    /*
     * Appended, not added: htmx_response_add_header() keeps one value per
     * name, so five cookies set through it arrive as one and the other
     * four are silently not set. Set-Cookie is the header whose whole
     * purpose is to repeat.
     */
    htmx_response_append_header(response, "Set-Cookie", cookie);
}

static HtmxResponse *
on_appearance(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    const gchar *theme = clawt_web_form_value(request, "theme");
    g_autoptr(HtmxElement) content = NULL;
    HtmxResponse *response;

    (void)params;

    content = appearance_content(request);
    response = settings_response(app, request, "appearance", content,
                                 "Applied.", FALSE);

    /*
     * Round-tripped through the library rather than stored as typed, so
     * only a nick the library knows is ever written. It came off a form
     * and ends up on the root element's data-theme; an unrecognised one
     * becomes "system", which is the same answer clawt-appearance gives
     * a config file naming a palette this build has not got.
     */
    /*
     * Round-tripped through the library so only a scheme it knows is
     * written -- including a palette read from a file, which has no
     * ClawtTheme value and would have been flattened to "system" by the
     * enum-based round trip this replaced.
     */
    {
        g_autoptr(ClawtAppearance) probe = clawt_appearance_new();

        clawt_appearance_set_scheme(probe, theme);
        set_look_cookie(response, "clawt_theme",
                        clawt_appearance_get_scheme(probe));
    }
    set_look_cookie(response, "clawt_font",
                    clawt_web_form_value(request, "font"));
    set_look_cookie(response, "clawt_font_size",
                    clawt_web_form_value(request, "font_size"));
    set_look_cookie(response, "clawt_mono",
                    clawt_web_form_value(request, "mono"));
    set_look_cookie(response, "clawt_mono_size",
                    clawt_web_form_value(request, "mono_size"));
    /*
     * The unit and the amount arrive as two fields and are stored as
     * one self-describing value, through the library's own formatter.
     * Two cookies would let them arrive apart -- a browser that kept
     * the amount and dropped the unit would read 640 as a percentage
     * and clamp it to the whole window, which is a setting nobody chose
     * and no error anywhere.
     */
    {
        ClawtMeasureUnit unit = clawt_measure_unit_from_nick(
            clawt_web_form_value(request, "measure_unit"));
        const gchar *amount = clawt_web_form_value(request, "measure");
        g_autofree gchar *stored = clawt_measure_to_string(
            unit, amount != NULL ? (gint)g_ascii_strtoll(amount, NULL, 10)
                                 : 0);

        set_look_cookie(response, "clawt_measure", stored);
    }
    /*
     * "1" is not written as a cookie at all -- an absent cookie already
     * means "show", which is the shipped behaviour, so choosing the
     * default leaves nothing behind rather than pinning it.  The same
     * reason an empty font is stored as no cookie rather than as the
     * browser's current family.
     */
    {
        const gchar *choice = clawt_web_form_value(request, "agent_desc");

        set_look_cookie(response, "clawt_agent_desc",
                        g_strcmp0(choice, "0") == 0 ? "0" : NULL);
    }

    /* "1" is the default, so it is no cookie at all, as above */
    {
        const gchar *faces = clawt_web_form_value(request, "faces");

        set_look_cookie(response, "clawt_faces",
                        g_strcmp0(faces, "0") == 0 ? "0" : NULL);
    }

    set_look_cookie(response, "clawt_run_gap",
                    clawt_web_form_value(request, "run_gap"));

    /*
     * Reloaded rather than swapped: the palette and the fonts are
     * applied by <style> blocks in a head that has already been parsed.
     */
    htmx_response_add_header(response, "HX-Refresh", "true");

    return response;
}

static HtmxResponse *
on_appearance_reset(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autoptr(HtmxElement) content = NULL;
    HtmxResponse *response;
    static const gchar *const names[] = {
        "clawt_theme", "clawt_font", "clawt_font_size",
        "clawt_mono", "clawt_mono_size",
        "clawt_measure", "clawt_run_gap", "clawt_agent_desc", "clawt_faces"
    };
    guint i;

    (void)params;

    content = appearance_content(request);
    response = settings_response(app, request, "appearance", content,
                                 "Following the browser again.", FALSE);

    for (i = 0; i < G_N_ELEMENTS(names); i++)
        set_look_cookie(response, names[i], NULL);

    htmx_response_add_header(response, "HX-Refresh", "true");

    return response;
}

static HtmxResponse *
on_folder_add(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    ClawtWebApp *app = user_data;
    const gchar *source = clawt_web_form_value(request, "source");
    const gchar *target = clawt_web_form_value(request, "target");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;

    (void)params;

    /*
     * An empty target means the same path inside, which is what people
     * mean nine times out of ten -- an agent told about ~/source finds
     * it at a path that reads the same in both places, so a note about
     * a file is a note either of you can follow.
     */
    clawt_web_payload_set(payload, "source", source);
    clawt_web_payload_set(payload, "target",
                          (target != NULL && *target != '\0') ? target
                                                              : source);
    clawt_web_payload_set(payload, "mode",
                          clawt_web_form_value(request, "mode"));

    /*
     * One list, and the *daemon* sorts it into teams and agents. One
     * place decides what naming a team means, and it is the one all
     * three clients talk to -- a client answering it from `team.list`
     * misses a team that agents are on but nobody declared, and files
     * the name where it matches nothing.
     */
    {
        const gchar *raw = clawt_web_form_value(request, "who");

        if (raw != NULL && *raw != '\0') {
            g_auto(GStrv) items = g_strsplit(raw, ",", -1);
            gsize n;

            for (n = 0; items[n] != NULL; n++)
                g_strstrip(items[n]);

            clawt_web_payload_set_list(payload, "who",
                                       (const gchar *const *)items);
        }
    }

    reply = clawt_web_app_call(app, "defaults.mount.add",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = folders_content(app);

    if (failure != NULL)
        return settings_response(app, request, "folders", content, failure,
                                 TRUE);

    return settings_response(app, request, "folders", content,
                             "Shared with every agent. Restart one for it "
                             "to reach its computer.", FALSE);
}

static HtmxResponse *
on_folder_remove(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    ClawtWebApp *app = user_data;
    const gchar *target = clawt_web_form_value(request, "target");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;

    (void)params;

    clawt_web_payload_set(payload, "target", target);

    reply = clawt_web_app_call(app, "defaults.mount.remove",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = folders_content(app);

    if (failure != NULL)
        return settings_response(app, request, "folders", content, failure,
                                 TRUE);

    return settings_response(app, request, "folders", content,
                             "No longer shared.", FALSE);
}

/*
 * egress.allow, one entry at a time.  The daemon checks an entry where it
 * arrives, so a metadata address or a typo comes back as the failure
 * banner rather than being saved.
 */
static HtmxResponse *
on_egress_allow(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    g_autofree gchar *failure = NULL;
    ClawtWebApp *app = user_data;
    const gchar *entry = clawt_web_form_value(request, "entry");
    gboolean removing = g_str_has_suffix(htmx_request_get_path(request),
                                         "/remove");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) content = NULL;

    (void)params;

    clawt_web_payload_set(payload, "entry", entry);

    reply = clawt_web_app_call(app,
                               removing ? "egress.allow.remove"
                                        : "egress.allow.add",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        failure = g_strdup(clawt_web_app_last_error(app));

    content = folders_content(app);

    if (failure != NULL)
        return settings_response(app, request, "folders", content, failure,
                                 TRUE);

    return settings_response(app, request, "folders", content,
                             removing ? "No longer allowed."
                                      : "Allowed. Gated agents can reach it "
                                        "from their next connection.",
                             FALSE);
}

void
clawt_web_register_settings(HtmxRouter *router, ClawtWebApp *app)
{
    htmx_router_get(router, "/settings", on_settings_index, app);
    htmx_router_get(router, "/settings/:page", on_settings_page, app);
    htmx_router_get(router, "/settings/spending/export", on_spending_export,
                    app);

    htmx_router_post(router, "/settings/fleet/pause", on_fleet_hold, app);
    htmx_router_post(router, "/settings/orchestration", on_orchestration_save,
                     app);
    htmx_router_post(router, "/settings/orchestration/room",
                     on_orchestration_room_save, app);
    htmx_router_post(router, "/settings/fleet/resume", on_fleet_hold, app);

    htmx_router_post(router, "/settings/images/download", on_image_download,
                     app);
    htmx_router_post(router, "/settings/images/:image/remove",
                     on_settings_action,
                     settings_action_new(app, "image.vm_remove", "image",
                                         "name", "images", "Removed."));
    htmx_router_post(router, "/settings/images/:image/cancel",
                     on_settings_action,
                     settings_action_new(app, "image.vm_cancel", "image",
                                         "name", "images", "Cancelled."));

    htmx_router_post(router, "/settings/folders/add", on_folder_add, app);
    htmx_router_post(router, "/settings/egress/add", on_egress_allow, app);
    htmx_router_post(router, "/settings/egress/remove", on_egress_allow, app);
    htmx_router_post(router, "/settings/folders/remove", on_folder_remove,
                     app);
    htmx_router_post(router, "/settings/pack/export", on_pack_action, app);
    htmx_router_post(router, "/settings/pack/preview", on_pack_action, app);
    htmx_router_post(router, "/settings/pack/import", on_pack_action, app);
    htmx_router_get(router, "/settings/history/:revision", on_history_open,
                    app);
    htmx_router_post(router, "/settings/history/:revision/restore",
                     on_history_restore, app);
    htmx_router_post(router, "/settings/projects/add", on_project_add, app);
    htmx_router_post(router, "/settings/projects/:project/save",
                     on_project_save, app);
    htmx_router_post(router, "/settings/projects/:project/remove",
                     on_settings_action,
                     settings_action_new(app, "project.remove", "project",
                                         "project", "projects",
                                         "Project removed."));
    htmx_router_post(router, "/settings/teams/add", on_team_add, app);
    htmx_router_post(router, "/settings/teams/:team/save", on_team_save, app);
    htmx_router_post(router, "/settings/teams/:team/remove",
                     on_settings_action,
                     settings_action_new(app, "team.remove", "team", "team",
                                         "teams", "Team removed."));

    htmx_router_post(router, "/settings/integrations/add", on_integration_add,
                     app);
    htmx_router_post(router, "/settings/integrations/:integration/health",
                     on_integration_health, app);
    htmx_router_post(router, "/settings/integrations/:integration/test",
                     on_settings_action,
                     settings_action_new(app, "integration.notify_test",
                                         "integration", "integration",
                                         "integrations", "Test sent."));
    htmx_router_post(router, "/settings/integrations/:integration/remove",
                     on_settings_action,
                     settings_action_new(app, "integration.remove",
                                         "integration", "name",
                                         "integrations",
                                         "Removed. Any credential file it "
                                         "wrote is still on disk."));

    /*
     * Before every /settings/connectors/:connector route, so "broker" is
     * never read as a connector's name.
     */
    htmx_router_post(router, "/settings/connectors/broker/start",
                     on_settings_action,
                     settings_action_new(app, "broker.start", "broker",
                                         "name", "connectors",
                                         "Starting."));
    htmx_router_post(router, "/settings/connectors/broker/stop",
                     on_settings_action,
                     settings_action_new(app, "broker.stop", "broker",
                                         "name", "connectors",
                                         "Stopping."));
    htmx_router_post(router, "/settings/connectors/broker/serve/:want",
                     on_broker_serve, app);
    htmx_router_post(router, "/settings/connectors/broker/restart",
                     on_settings_action,
                     settings_action_new(app, "broker.restart", "broker",
                                         "name", "connectors",
                                         "Restarting."));
    /* the same, for the fleet's mail server and an inbox's Check now */
    htmx_router_post(router, "/settings/connectors/mailserver/start",
                     on_settings_action,
                     settings_action_new(app, "mailserver.start", "mailserver",
                                         "name", "connectors", "Starting."));
    htmx_router_post(router, "/settings/connectors/mailserver/stop",
                     on_settings_action,
                     settings_action_new(app, "mailserver.stop", "mailserver",
                                         "name", "connectors", "Stopping."));
    htmx_router_post(router, "/settings/connectors/mailserver/restart",
                     on_settings_action,
                     settings_action_new(app, "mailserver.restart", "mailserver",
                                         "name", "connectors", "Restarting."));
    htmx_router_post(router, "/settings/connectors/inbox/:agent/:label/check",
                     on_inbox_check, app);
    htmx_router_post(router, "/settings/connectors/add", on_connector_add,
                     app);
    htmx_router_post(router, "/settings/connectors/registry-refresh",
                     on_registry_refresh, app);
    htmx_router_post(router, "/settings/connectors/directory-thresholds",
                     on_connector_directory_thresholds, app);
    htmx_router_post(router, "/settings/connectors/:connector/directory",
                     on_connector_directory, app);
    htmx_router_post(router, "/settings/connectors/:connector/budget",
                     on_connector_budget, app);
    htmx_router_post(router, "/settings/connectors/:connector/apps",
                     on_connector_apps, app);
    htmx_router_post(router, "/settings/connectors/:connector/authorize",
                     on_connector_authorize, app);
    htmx_router_post(router, "/settings/connectors/:connector/await",
                     on_connector_await, app);
    htmx_router_post(router, "/settings/connectors/:connector/refresh",
                     on_settings_action,
                     settings_action_new(app, "connector.refresh",
                                         "connector", "name", "connectors",
                                         "Refreshed."));
    htmx_router_post(router, "/settings/connectors/:connector/revoke",
                     on_connector_revoke, app);
    htmx_router_post(router, "/settings/connectors/:connector/remove",
                     on_connector_remove, app);

    htmx_router_post(router, "/settings/appearance", on_appearance, app);
    htmx_router_post(router, "/settings/appearance/reset",
                     on_appearance_reset, app);

    htmx_router_post(router, "/settings/connections/add", on_connection_add,
                     app);
    htmx_router_post(router, "/settings/connections/pair",
                     on_connection_pair, app);
    htmx_router_post(router, "/settings/devices/pair", on_device_pair, app);
    htmx_router_get(router, "/settings/devices/pair-status",
                    on_device_pair_status, app);
    htmx_router_post(router, "/settings/devices/pair-cancel",
                     on_device_pair_cancel, app);
    htmx_router_post(router, "/settings/devices/:device/revoke",
                     on_device_revoke, app);
    htmx_router_post(router, "/settings/federation/invite", on_federation_invite, app);
    htmx_router_post(router, "/settings/federation/inspect", on_federation_inspect, app);
    htmx_router_post(router, "/settings/federation/accept", on_federation_accept, app);
    htmx_router_post(router, "/settings/federation-rules/:verb", on_federation_rules, app);
    htmx_router_post(router, "/settings/federation/:peer/:verb", on_federation_peer, app);
    htmx_router_post(router, "/settings/connections/:connection/use",
                     on_connection_use, app);
    htmx_router_post(router, "/settings/connections/:connection/check",
                     on_connection_check, app);
    htmx_router_post(router, "/settings/connections/:connection/forget",
                     on_connection_forget, app);
}
