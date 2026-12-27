/*
 * test-lrgui-widgets.c - The real clawtilla-lrg, laid out with no window
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Builds the whole client -- shell, every page, every Settings page, the
 * dialogs -- on a libregnum canvas with no window and no GL context, and
 * lays it out.  A canvas lays out without a window (drawing is what needs
 * GL), so this is the client's own code, not a copy of it.
 *
 * The client is pointed at a socket that does not exist.  Every request
 * a page makes on being shown therefore fails, which is the path a page
 * is least likely to have been looked at on: it must not crash, must not
 * leave the page half-built, and must not toast "not connected" over the
 * banner that already says so.
 *
 * Structure is asserted through libregnum's inspector snapshot, the same
 * JSON `clawtilla-lrg --self-test` prints.
 *
 * Built only with LRG_BACKEND=1 (it links libregnum).
 */

#include "clawt-lrg.h"
#include "clawt-test-util.h"

#include <string.h>

static gchar *scratch = NULL;

typedef struct {
    ClawtLrgApp *app;
} Fixture;

static void
drain(ClawtLrgApp *app)
{
    guint i;

    /* every failed request answers on a later iteration */
    for (i = 0; i < 50; i++) {
        while (g_main_context_iteration(app->context, FALSE))
            ;
        g_usleep(1000);
    }
}

static gchar *
snapshot(ClawtLrgApp *app)
{
    g_autoptr(LrgUIInspector) inspector = lrg_ui_inspector_new();

    lrg_widget_set_size(LRG_WIDGET(app->canvas), 1280.0f, 800.0f);
    lrg_widget_set_size(app->backdrop, 1280.0f, 800.0f);
    lrg_widget_set_size(app->root, 1280.0f, 800.0f);
    lrg_widget_layout(LRG_WIDGET(app->canvas));

    lrg_ui_inspector_set_canvas(inspector, app->canvas);
    return lrg_ui_inspector_snapshot_json(inspector, FALSE);
}

/*
 * One app for the whole binary, as in the real client: every page keeps
 * its state in a static (one window per process, clients/lrg/clawt-lrg.h),
 * so building a second app in the same process would test a situation
 * the client never meets.  Each test starts from the Chat page.
 */
static ClawtLrgApp *shared = NULL;

static void
fixture_set_up(Fixture *fixture, gconstpointer user_data)
{
    if (shared == NULL) {
        g_autofree gchar *socket =
            g_build_filename(scratch, "absent.sock", NULL);
        g_autoptr(ClawtConnection) connection =
            clawt_connection_new_local("Test", socket);
        g_autoptr(ClawtClient) client =
            clawt_connection_create_client(connection);

        shared = clawt_lrg_app_new(client, connection);
        clawt_lrg_app_build(shared);
    }

    fixture->app = shared;
    clawt_lrg_show_page(shared, CLAWT_PAGE_CHAT);
    drain(shared);
}

static void
fixture_tear_down(Fixture *fixture, gconstpointer user_data)
{
    /* close whatever a test left open, so the next starts clean */
    while (lrg_canvas_get_popup_count(fixture->app->canvas) > 0)
        lrg_canvas_dismiss_popup(fixture->app->canvas,
                                 lrg_canvas_get_top_popup(fixture->app->canvas));
}

static void
test_every_page_builds_and_lays_out(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;
    guint n = clawt_page_count();
    guint i;

    for (i = 0; i < n; i++) {
        ClawtPage page = (ClawtPage)i;
        const ClawtLrgPage *impl = clawt_lrg_page_for(page);
        g_autofree gchar *json = NULL;
        LrgWidget *visible;

        /* every page the library has, this client has */
        g_assert_nonnull(impl);
        g_assert_cmpint(impl->page, ==, page);
        g_assert_nonnull(impl->build);

        clawt_lrg_show_page(app, page);
        drain(app);
        json = snapshot(app);

        g_assert_cmpint(app->page, ==, page);

        visible = lrg_switcher_get_visible_child(LRG_SWITCHER(app->switcher));
        g_assert_nonnull(visible);
        g_assert_cmpfloat(lrg_widget_get_width(visible), >, 0.0f);
        g_assert_cmpfloat(lrg_widget_get_height(visible), >, 0.0f);

        /* the page is the switcher's child named for it */
        g_assert_cmpstr(lrg_switcher_get_visible_child_name(
                            LRG_SWITCHER(app->switcher)),
                        ==, clawt_page_nick(page));
        g_assert_nonnull(json);
    }
}

/* Whether any text on screen contains @needle. */
static gboolean
shows(ClawtLrgApp *app, const gchar *needle)
{
    g_autoptr(GPtrArray) texts = NULL;
    guint i;

    g_free(snapshot(app));
    texts = clawt_lrg_visible_texts(app->canvas);

    for (i = 0; i < texts->len; i++) {
        if (strstr(g_ptr_array_index(texts, i), needle) != NULL)
            return TRUE;
    }

    return FALSE;
}

/*
 * The first visible widget that reaches past @right, or NULL.  Hidden
 * widgets are skipped with everything under them, since a switcher's
 * other pages are laid out wherever they were left.
 */
static LrgWidget *
first_past(LrgWidget *widget, gfloat right)
{
    GList *l;

    if (!lrg_widget_get_visible(widget))
        return NULL;

    if (lrg_widget_get_world_x(widget) + lrg_widget_get_width(widget) >
        right + 0.5f)
        return widget;

    if (!LRG_IS_CONTAINER(widget))
        return NULL;

    for (l = lrg_container_get_children(LRG_CONTAINER(widget)); l != NULL;
         l = l->next) {
        LrgWidget *found = first_past(l->data, right);

        if (found != NULL)
            return found;
    }

    return NULL;
}

/* Lays the window out at @width x @height, as a resize to it would. */
static void
resize_to(ClawtLrgApp *app, gfloat width, gfloat height)
{
    lrg_widget_set_size(LRG_WIDGET(app->canvas), width, height);
    lrg_widget_set_size(app->backdrop, width, height);
    lrg_widget_set_size(app->root, width, height);
    clawt_lrg_window_resize(app, width, height);
    lrg_widget_layout(LRG_WIDGET(app->canvas));
    lrg_widget_layout(LRG_WIDGET(app->canvas));
}

/*
 * Every page fits the window: at the size it opens at, and after being
 * shrunk to the smallest the window allows.  The header once took a
 * chief of staff's whole one-line description and ran the island, the
 * alerts and the menu off the right edge; a box never took space back
 * from a child, and a label kept the width it had before a shrink.
 * Shrinking is part of the test because that is where the second
 * happened -- a window that opened small was fine.
 */
static void
test_every_page_fits_the_window(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;
    guint n = clawt_page_count();
    guint i;

    /*
     * A header with more to say than the window has room for: a room
     * with no agent is titled by its id, which nothing bounds.  With a
     * daemon this is the selected agent's description; disconnected, a
     * long room id is the same one-line label at the same width.
     */
    clawt_lrg_select_room(app, "a-room-whose-name-goes-on-for-much-longer-"
                               "than-any-window-is-wide-because-somebody-"
                               "typed-a-whole-sentence-into-the-id-field-"
                               "and-the-header-must-cut-it-short-not-run-"
                               "the-island-and-the-menu-off-the-edge");
    drain(app);

    for (i = 0; i < n; i++) {
        ClawtPage page = (ClawtPage)i;
        LrgWidget *past;

        clawt_lrg_show_page(app, page);
        drain(app);

        resize_to(app, 1600.0f, 900.0f);
        past = first_past(LRG_WIDGET(app->canvas), 1600.0f);
        if (past != NULL)
            g_error("%s: a %s ends at %.0f in a 1600-wide window",
                    clawt_page_nick(page), G_OBJECT_TYPE_NAME(past),
                    lrg_widget_get_world_x(past) + lrg_widget_get_width(past));

        resize_to(app, (gfloat)CLAWT_LRG_MIN_WIDTH,
                  (gfloat)CLAWT_LRG_MIN_HEIGHT);
        past = first_past(LRG_WIDGET(app->canvas),
                          (gfloat)CLAWT_LRG_MIN_WIDTH);
        if (past != NULL)
            g_error("%s: a %s ends at %.0f after shrinking to %d",
                    clawt_page_nick(page), G_OBJECT_TYPE_NAME(past),
                    lrg_widget_get_world_x(past) + lrg_widget_get_width(past),
                    CLAWT_LRG_MIN_WIDTH);
    }

    /* back to the size, and the selection, the other tests expect */
    clawt_lrg_select_room(app, NULL);
    drain(app);
    resize_to(app, 1280.0f, 800.0f);
}

/*
 * The sidebar folds away and comes back, and a narrow window makes it a
 * drawer over the page.  Wide, the choice is saved in appearance.yaml
 * (the next window opens the same way); narrow, it is not -- a small
 * window is not a decision about the sidebar.  Choosing a room from the
 * drawer closes it.
 */
static gboolean
sidebar_pump_tick(gpointer user_data)
{
    (void)user_data;
    return G_SOURCE_CONTINUE;
}

/*
 * The wide toggle saves through the debounced writer. The file matches
 * only after the main context has run that write. A 50 ms tick keeps
 * the blocking iteration from sitting forever if nothing else is armed.
 */
static void
pump_sidebar_saved(gboolean collapsed)
{
    gint64 start = g_get_monotonic_time();
    gboolean matched = FALSE;
    guint tick = g_timeout_add(50, sidebar_pump_tick, NULL);

    while (g_get_monotonic_time() - start < 3 * G_USEC_PER_SEC) {
        g_autoptr(ClawtAppearance) saved = clawt_appearance_load(NULL, NULL);

        if (saved != NULL &&
            clawt_appearance_get_sidebar_collapsed(saved) == collapsed) {
            matched = TRUE;
            break;
        }

        g_main_context_iteration(NULL, TRUE);
    }

    g_source_remove(tick);
    g_assert_true(matched);
}

static void
test_sidebar_toggles_and_drawers(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;
    g_autoptr(ClawtAppearance) saved = NULL;
    gfloat wide_column;

    /* wide: beside the page, then hidden, and saved */
    resize_to(app, 1600.0f, 900.0f);
    g_assert_true(clawt_lrg_window_sidebar_shown(app));
    g_assert_true(lrg_widget_get_parent(app->sidebar) != LRG_CONTAINER(app->canvas));
    wide_column = lrg_widget_get_width(app->switcher);

    clawt_lrg_window_toggle_sidebar(app);
    resize_to(app, 1600.0f, 900.0f);
    g_assert_false(clawt_lrg_window_sidebar_shown(app));
    /* its width went to the page */
    g_assert_cmpfloat(lrg_widget_get_width(app->switcher), >, wide_column);
    pump_sidebar_saved(TRUE);
    saved = clawt_appearance_load(NULL, NULL);
    g_assert_nonnull(saved);
    g_assert_true(clawt_appearance_get_sidebar_collapsed(saved));

    clawt_lrg_window_toggle_sidebar(app);
    resize_to(app, 1600.0f, 900.0f);
    g_assert_true(clawt_lrg_window_sidebar_shown(app));
    pump_sidebar_saved(FALSE);

    /* narrow: hidden whatever was saved, and the toggle opens a drawer */
    resize_to(app, 700.0f, 600.0f);
    g_assert_false(clawt_lrg_window_sidebar_shown(app));
    clawt_lrg_window_toggle_sidebar(app);
    resize_to(app, 700.0f, 600.0f);
    g_assert_true(clawt_lrg_window_sidebar_shown(app));
    g_assert_true(lrg_widget_get_parent(app->sidebar) == LRG_CONTAINER(app->canvas));
    g_assert_cmpfloat(lrg_widget_get_height(app->sidebar), ==, 600.0f);
    /* over the page, not beside it: the page keeps the window's width */
    g_assert_cmpfloat(lrg_widget_get_x(app->switcher), <, 10.0f);

    /* choosing from the drawer closes it */
    clawt_lrg_select_room(app, "standup");
    resize_to(app, 700.0f, 600.0f);
    g_assert_false(clawt_lrg_window_sidebar_shown(app));
    g_assert_true(lrg_widget_get_parent(app->sidebar) != LRG_CONTAINER(app->canvas));

    /* and wide again, it is beside the page as the person left it */
    clawt_lrg_select_room(app, NULL);
    resize_to(app, 1280.0f, 800.0f);
    g_assert_true(clawt_lrg_window_sidebar_shown(app));
}

static void
test_section_tabs_walk_the_library(Fixture *fixture, gconstpointer data)
{
    guint n = clawt_section_count();
    guint i;

    /* every section's name is drawn, read from the library's table */
    for (i = 0; i < n; i++)
        g_assert_true(shows(fixture->app, clawt_section_nth_label(i)));

    /* and only the visible page's text: Settings' pages are not on screen */
    g_assert_false(shows(fixture->app, "Cloud images"));
}

/*
 * A notice about how the window started stays up long enough to read.
 * It is queued before the first frame, and at libregnum's default 3.5 s
 * the remembered-connection notice was visible for about a second and a
 * half.  Breaks if the start notice falls back to the default, or if an
 * ordinary toast stops using it.
 */
/*
 * The duration of the visible toast saying @text.  By text, because the
 * app is shared and another toast may still be up.
 */
static gdouble
toast_duration(ClawtLrgApp *app, const gchar *text)
{
    guint i;

    drain(app);

    for (i = 0; i < lrg_toast_queue_get_n_visible(app->toasts); i++) {
        LrgToast *toast = lrg_toast_queue_get_visible_toast(app->toasts, i);

        if (toast != NULL &&
            g_strcmp0(lrg_toast_get_message(toast), text) == 0)
            return lrg_toast_get_duration(toast);
    }

    g_assert_not_reached();
    return 0.0;
}

/*
 * The app is shared by every test here, and a later one asserts that
 * nothing has been toasted (/lrgui/widgets/disconnected): leave neither
 * a toast on screen nor the sentence the de-duplication remembers.
 */
static void
forget_toasts(ClawtLrgApp *app)
{
    lrg_toast_queue_clear(app->toasts);
    g_clear_pointer(&app->last_toast, g_free);
    app->last_toast_at = 0;
}

static void
test_start_notice_stays_up(Fixture *fixture, gconstpointer data)
{
    (void)data;

    clawt_lrg_toast_for(fixture->app, "how this window started",
                        CLAWT_LRG_START_NOTICE_SECONDS);
    g_assert_cmpfloat(toast_duration(fixture->app, "how this window started"),
                      ==, CLAWT_LRG_START_NOTICE_SECONDS);
    g_assert_cmpfloat(CLAWT_LRG_START_NOTICE_SECONDS, >=, 8.0);
    forget_toasts(fixture->app);
}

/* And an ordinary toast keeps libregnum's default. */
static void
test_ordinary_toast_default(Fixture *fixture, gconstpointer data)
{
    (void)data;

    clawt_lrg_toast(fixture->app, "an ordinary toast");
    g_assert_cmpfloat(toast_duration(fixture->app, "an ordinary toast"),
                      ==, LRG_TOAST_DEFAULT_DURATION);
    forget_toasts(fixture->app);
}

static void
test_disconnected_says_so_once(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;
    g_autofree gchar *json = NULL;

    clawt_lrg_update_island(app);
    clawt_lrg_update_banner(app);
    json = snapshot(app);
    g_assert_nonnull(json);

    /* the island and the banner say it; nothing else needs to */
    g_assert_true(shows(app, "Not connected"));
    g_assert_true(lrg_widget_get_visible(app->banner));
    g_assert_true(lrg_widget_has_class(app->island_widget,
                                       "clawt-island-alert"));

    /*
     * Every page's requests failed with NOT_CONNECTED while it was shown;
     * none of them may have reached the toast queue.
     */
    g_assert_null(app->last_toast);
}

/*
 * A linked fleet's row is laid out with its buttons.  It once released the
 * action box it had handed to the row, so adding the row measured a freed
 * widget: a critical here, and in the client a row with no buttons and a
 * segfault for anything walking the tree.  The fixture has no daemon, so
 * the page never builds a row itself -- hence the rows are made directly.
 */
static void
test_federation_peer_rows(Fixture *fixture, gconstpointer data)
{
    static const gchar *const peers[] = {
        "{\"alias\":\"lab\",\"label\":\"Lab\",\"tier\":\"trusted\","
        "\"tier_tone\":\"accent\",\"status\":\"active\",\"health\":\"live\","
        "\"health_tone\":\"success\"}",
        "{\"alias\":\"old\",\"label\":\"Old\",\"tier\":\"owned\","
        "\"tier_tone\":\"success\",\"status\":\"revoked\",\"health\":\"revoked\","
        "\"health_tone\":\"error\"}",
    };
    LrgWidget *list = clawt_lrg_vbox(6.0f);
    guint i;

    (void)data;
    for (i = 0; i < G_N_ELEMENTS(peers); i++) {
        g_autoptr(JsonNode) node = json_from_string(peers[i], NULL);
        LrgWidget *row = clawt_lrg_settings_federation_peer_row(fixture->app,
                                                                json_node_get_object(node));

        g_assert_true(LRG_IS_WIDGET(row));
        clawt_lrg_take(list, row);
    }
    lrg_widget_set_size(list, 900.0f, 400.0f);
    lrg_widget_layout(list);
    g_assert_cmpuint(g_list_length(lrg_container_get_children(LRG_CONTAINER(list))), ==, 2);
    g_object_unref(list);
}

static void
test_every_settings_page_builds(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;
    const ClawtLrgSettingsPage *const *pages = clawt_lrg_settings_pages();
    guint n = 0;
    guint i;

    g_assert_nonnull(pages);

    for (i = 0; pages[i] != NULL; i++) {
        g_assert_nonnull(pages[i]->id);
        g_assert_nonnull(pages[i]->title);
        g_assert_nonnull(pages[i]->build);

        clawt_lrg_open_settings(app, pages[i]->id);
        drain(app);
        g_free(snapshot(app));
        n++;
    }

    /*
     * Images, Teams, Projects, History, Pack, Spending, Orchestration,
     * Integrations, Connectors, Folders, Appearance, Devices, Federation
     * -- GTK's pages -- and Connections last.  A page added to the table
     * without a line here fails this count, which is the point: it means
     * the new page was never opened by this test's loop on purpose.
     */
    g_assert_cmpuint(n, ==, 14);
    g_assert_cmpstr(pages[n - 1]->id, ==, "connections");

    /* every id distinct, or clawt_lrg_open_settings() opens the wrong one */
    for (i = 0; i < n; i++) {
        guint j;

        for (j = i + 1; j < n; j++)
            g_assert_cmpstr(pages[i]->id, !=, pages[j]->id);
    }
}

static void
test_dialogs_open(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;

    clawt_lrg_new_agent_dialog(app);
    drain(app);
    g_free(snapshot(app));

    clawt_lrg_import_agent_dialog(app);
    drain(app);
    g_free(snapshot(app));

    clawt_lrg_new_room_dialog(app);
    drain(app);
    g_free(snapshot(app));

    clawt_lrg_navigation_open(app);
    drain(app);
    g_free(snapshot(app));

    g_assert_cmpuint(lrg_canvas_get_popup_count(app->canvas), >, 0);
}

static void
test_appearance_applies_live(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    /*
     * Held, not merely remembered: a freed theme's address is the first
     * the next allocation reuses, so comparing a bare pointer can say
     * "unchanged" about a window that was re-themed.
     */
    g_autoptr(LrgTheme) before = g_object_ref(app->theme);
    guint i;

    /* every scheme and material re-themes the running window */
    for (i = 0; i < clawt_appearance_scheme_count(); i++) {
        clawt_appearance_set_scheme(appearance,
                                    clawt_appearance_scheme_nth_nick(i));
        clawt_appearance_set_lrg_material(
            appearance, clawt_lrg_material_nth(i % clawt_lrg_material_count()));
        clawt_lrg_app_apply_appearance(app, appearance);
        g_assert_true(lrg_theme_get_default() == app->theme);
        g_assert_true(app->theme != before);
        g_assert_true(g_str_has_suffix(lrg_theme_get_name(app->theme),
                                       clawt_appearance_scheme_nth_nick(i)));
        g_free(snapshot(app));
    }

}

/*
 * Typing "/" with a fleet's worth of skills must not stall the window.
 *
 * The list was rebuilt from nothing on every keystroke, one wrapping
 * paragraph per row, and each row added to the box measured every row
 * before it -- with sixty skills and their descriptions that was seconds
 * per key, which reads as the window hanging the moment the list opens.
 */
static JsonNode *
many_skills(guint n)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    guint i;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "commands");
    json_builder_begin_array(builder);
    for (i = 0; i < n; i++) {
        g_autofree gchar *name = g_strdup_printf("skill-%02u", i);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "name");
        json_builder_add_string_value(builder, name);
        json_builder_set_member_name(builder, "description");
        json_builder_add_string_value(builder,
            "Use this skill when the work at hand calls for a long, careful, "
            "multi-step procedure that a model would otherwise improvise, "
            "including reading, planning, writing, testing and reporting back "
            "with the evidence for each step it took along the way.");
        json_builder_end_object(builder);
    }
    json_builder_end_array(builder);
    json_builder_end_object(builder);
    return json_builder_get_root(builder);
}

static void
test_typing_a_slash_stays_quick(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;
    g_autoptr(JsonNode) skills = many_skills(60);
    const gchar *typed[] = { "/", "/s", "/sk", "/ski", "/skil", "/skill", "/skill-", "/" };
    gint64 start;
    gint64 worst = 0;
    guint rows = 0;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(typed); i++) {
        g_autofree gchar *json = NULL;
        gint64 took;

        start = g_get_monotonic_time();
        rows = clawt_lrg_chat_debug_type(app, typed[i], skills);
        json = snapshot(app);
        took = g_get_monotonic_time() - start;
        worst = MAX(worst, took);
    }

    g_test_message("typing a slash: worst keystroke %.1f ms, %u rows",
                   (gdouble)worst / 1000.0, rows);
    g_assert_cmpuint(rows, >, 0);
    g_assert_cmpint(worst, <, 100 * 1000);

    clawt_lrg_chat_debug_type(app, "", NULL);
}

/*
 * Somebody's words, escaped and drawn, read as they were written.
 *
 * The escaper wrote CommonMark's hard break -- a backslash before the
 * newline -- and LrgMarkdownLabel has none, so a decision's question
 * was drawn as "configuration.\ \ Its reason, in its own words:\ ```".
 * Each line is a paragraph now, and no backslash reaches the screen.
 */
static void
test_escaped_lines_draw_without_backslashes(void)
{
    g_autofree gchar *escaped = clawt_lrg_markdown_escape(
        "beta asks for a rebuild.\n\nIts reason:\n```\nthe *db* is_bad\n```");
    g_autoptr(LrgMarkdownLabel) label = lrg_markdown_label_new(escaped);
    g_autoptr(GString) all = g_string_new(NULL);
    guint i;

    for (i = 0; i < lrg_markdown_label_get_n_blocks(label); i++) {
        g_string_append(all, lrg_markdown_label_get_block_text(label, i));
        g_string_append_c(all, '|');
    }

    g_assert_null(strchr(all->str, '\\'));
    g_assert_cmpstr(all->str, ==,
                    "beta asks for a rebuild.|Its reason:|```|"
                    "the *db* is_bad|```|");
}

/* The first LrgCheckbox under @widget labelled @label, or NULL. */
static LrgCheckbox *
find_checkbox(LrgWidget *widget, const gchar *label)
{
    GList *l;

    if (LRG_IS_CHECKBOX(widget) &&
        g_strcmp0(lrg_checkbox_get_label(LRG_CHECKBOX(widget)), label) == 0)
        return LRG_CHECKBOX(widget);

    if (!LRG_IS_CONTAINER(widget))
        return NULL;

    for (l = lrg_container_get_children(LRG_CONTAINER(widget)); l != NULL;
         l = l->next) {
        LrgCheckbox *found = find_checkbox(l->data, label);

        if (found != NULL)
            return found;
    }

    return NULL;
}

/*
 * The Flow page's "Include your own chats" switch.  Its handler took two
 * arguments for a signal that passes three, read the new state as the
 * app, and the first click crashed the client.  Clicked both ways here,
 * through the signal the click emits.
 */
static void
test_the_flow_switch_does_not_crash(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;
    LrgCheckbox *include;

    clawt_lrg_show_page(app, CLAWT_PAGE_FLOW);
    drain(app);
    g_free(snapshot(app));

    include = find_checkbox(LRG_WIDGET(app->canvas),
                            "Include your own chats");
    g_assert_nonnull(include);

    lrg_checkbox_set_checked(include, TRUE);
    g_signal_emit_by_name(include, "toggled", TRUE);
    drain(app);
    lrg_checkbox_set_checked(include, FALSE);
    g_signal_emit_by_name(include, "toggled", FALSE);
    drain(app);
}

/* ── Things that fit their slot ─────────────────────────────────────── */

/*
 * The first visible widget under @widget whose bottom is below @bottom,
 * or NULL: the vertical half of first_past(), for a slot of fixed height.
 */
static LrgWidget *
first_below(LrgWidget *widget, gfloat bottom)
{
    GList *l;

    if (!lrg_widget_get_visible(widget))
        return NULL;

    if (lrg_widget_get_world_y(widget) + lrg_widget_get_height(widget) >
        bottom + 0.5f)
        return widget;

    if (!LRG_IS_CONTAINER(widget))
        return NULL;

    for (l = lrg_container_get_children(LRG_CONTAINER(widget)); l != NULL;
         l = l->next) {
        LrgWidget *found = first_below(l->data, bottom);

        if (found != NULL)
            return found;
    }

    return NULL;
}

/*
 * The first label under @widget that draws past its own allocation, or
 * NULL.  A one-line label given less width than its text keeps the
 * width it was given and paints the rest over whatever is beside it --
 * so first_past() sees nothing wrong, and the screen does.  An
 * ellipsized label cuts its text at the allocation instead.
 */
static LrgWidget *
first_overdrawn(LrgWidget *widget)
{
    GList *l;

    if (!lrg_widget_get_visible(widget))
        return NULL;

    if (LRG_IS_LABEL(widget) && !lrg_label_get_ellipsize(LRG_LABEL(widget))) {
        gfloat natural = 0.0f;

        lrg_widget_measure(widget, &natural, NULL);

        if (natural > lrg_widget_get_width(widget) + 0.5f)
            return widget;
    }

    if (!LRG_IS_CONTAINER(widget))
        return NULL;

    for (l = lrg_container_get_children(LRG_CONTAINER(widget)); l != NULL;
         l = l->next) {
        LrgWidget *found = first_overdrawn(l->data);

        if (found != NULL)
            return found;
    }

    return NULL;
}

/*
 * @child laid out in a slot of @width x @height, the way a list row or a
 * tile is given one.  The slot is returned; @child is its only child.
 */
static LrgWidget *
in_slot(LrgWidget *child, gfloat width, gfloat height)
{
    LrgWidget *slot = clawt_lrg_vbox(0.0f);

    clawt_lrg_take(slot, child);
    lrg_widget_set_size(slot, width, height);
    lrg_widget_layout(slot);
    lrg_widget_layout(slot);

    return slot;
}

#define LONG_PREVIEW \
    "2m ago \302\267 beta: **Beta** heard: there is another one you are " \
    "also in, and it has been going for a while now with nobody saying " \
    "anything that would let the reader of this list tell it apart"

/*
 * A Flow conversation row stays inside the 64 the list draws it at.  The
 * last message under the room's name wrapped, so a row was three lines
 * tall in a 64-high slot and the rows drew over one another.
 */
static void
test_a_flow_row_fits_its_height(void)
{
    g_autoptr(LrgWidget) wrapping = NULL;
    g_autoptr(LrgWidget) one_line = NULL;
    LrgWidget *row;

    /* the wrapping row is the bug: it does not fit, and this can see it */
    wrapping = in_slot(clawt_lrg_row("alpha, beta and gamma", LONG_PREVIEW),
                       300.0f, 64.0f);
    g_assert_nonnull(first_below(wrapping, 64.0f));

    row = clawt_lrg_row_one_line("alpha, beta and gamma", LONG_PREVIEW);
    clawt_lrg_row_add_suffix(row, clawt_lrg_label("5", "caption"));
    one_line = in_slot(row, 300.0f, 64.0f);

    g_assert_null(first_below(one_line, 64.0f));
    g_assert_null(first_past(one_line, 300.0f));
    g_assert_null(first_overdrawn(one_line));

    /* and the subtitle is still there, cut short rather than dropped */
    g_assert_nonnull(clawt_lrg_row_subtitle(row));
    g_assert_true(lrg_label_get_ellipsize(
        LRG_LABEL(clawt_lrg_row_subtitle(row))));
}

/*
 * A skill tile's text stays on the tile.  The description was a 60
 * character line on a 240-wide tile, drawn past the card's edge and over
 * the next tile; the name can be as long.
 */
static void
test_a_skill_tile_keeps_its_text_inside(void)
{
    g_autoptr(JsonObject) skill = json_object_new();
    g_autoptr(LrgWidget) slot = NULL;
    LrgWidget *tile = clawt_lrg_vbox(6.0f);

    json_object_set_string_member(skill, "name",
                                  "web-research-with-citations-and-more");
    json_object_set_string_member(skill, "description",
        "Search the web, read pages, run LQL queries and get cited "
        "research answers back as org for the notes repository.");
    json_object_set_boolean_member(skill, "enabled", TRUE);

    lrg_container_set_padding(LRG_CONTAINER(tile), 12.0f);
    clawt_lrg_skill_tile_fill(tile, skill);
    slot = in_slot(tile, 240.0f, 112.0f);

    g_assert_null(first_past(slot, 240.0f));
    g_assert_null(first_below(slot, 112.0f));
    g_assert_null(first_overdrawn(slot));

    /* a plain label with the same line is the bug, and this sees it */
    {
        g_autoptr(LrgWidget) old = in_slot(
            clawt_lrg_label("Search the web, read pages, run LQL queries "
                            "and get cited re...", "muted"),
            216.0f, 20.0f);

        g_assert_nonnull(first_overdrawn(old));
    }
}

/* ── Generated faces (0.53.0) ──────────────────────────────────────── */

/*
 * The eyes turn toward the pointer, easing rather than jumping, and come
 * back when it leaves.  The same through the row's catcher, which sits
 * on top of the face and gets the pointer first: a face that only saw
 * pointers on its own 34 pixels would barely move.
 */
static void
test_face_follows_the_pointer(void)
{
    g_autoptr(LrgWidget) face = clawt_lrg_face_new("scout", 1, "#22b573", 34.0f);
    g_autoptr(LrgWidget) catcher = LRG_WIDGET(lrg_custom_widget_new());
    gdouble look_x;
    gdouble target_x;
    guint frames = 0;

    clawt_lrg_faces_set_animate(TRUE);
    g_assert_true(clawt_lrg_is_face(face));
    g_assert_false(clawt_lrg_is_face(catcher));

    /* far to the right of a face at the origin: the whole way */
    clawt_lrg_face_point_at(face, 500.0f, 17.0f);
    clawt_lrg_face_get_pose(face, &look_x, NULL, &target_x, NULL);
    g_assert_cmpfloat(target_x, ==, 1.0);
    g_assert_cmpfloat(look_x, ==, 0.0);

    clawt_lrg_face_step(face, 16.0);
    clawt_lrg_face_get_pose(face, &look_x, NULL, NULL, NULL);
    g_assert_cmpfloat(look_x, >, 0.0);
    g_assert_cmpfloat(look_x, <, 1.0);

    clawt_lrg_face_look_away(face);
    while (clawt_lrg_face_step(face, 16.0) && frames++ < 100)
        ;
    clawt_lrg_face_get_pose(face, &look_x, NULL, &target_x, NULL);
    g_assert_cmpfloat(look_x, ==, 0.0);

    /* through a tracked area: the catcher's events move the eyes */
    clawt_lrg_face_track(face, catcher);
    {
        g_autoptr(LrgUIEvent) move = lrg_ui_event_new_mouse_move(-400.0f,
                                                                 17.0f);
        g_autoptr(LrgUIEvent) leave =
            lrg_ui_event_new(LRG_UI_EVENT_POINTER_LEAVE);
        gboolean consumed = TRUE;

        g_signal_emit_by_name(catcher, "event", move, &consumed);
        g_assert_false(consumed);  /* the row still gets its click */
        clawt_lrg_face_get_pose(face, NULL, NULL, &target_x, NULL);
        g_assert_cmpfloat(target_x, ==, -1.0);

        g_signal_emit_by_name(catcher, "event", leave, &consumed);
        clawt_lrg_face_get_pose(face, NULL, NULL, &target_x, NULL);
        g_assert_cmpfloat(target_x, ==, 0.0);
    }

    /* motion off: the pointer does nothing */
    clawt_lrg_faces_set_animate(FALSE);
    clawt_lrg_face_point_at(face, 500.0f, 17.0f);
    clawt_lrg_face_get_pose(face, NULL, NULL, &target_x, NULL);
    g_assert_cmpfloat(target_x, ==, 0.0);
    clawt_lrg_faces_set_animate(TRUE);
}

/*
 * The avatar builder draws what the daemon resolved: a face for a
 * shape, the letter disc for initials and for a shape this build does
 * not know -- and keeps the face findable for the row to track.
 */
static void
test_avatar_draws_the_noted_face(void)
{
    g_autoptr(LrgWidget) with_face = NULL;
    g_autoptr(LrgWidget) with_disc = NULL;
    LrgWidget *face;

    clawt_lrg_face_note("scout", "cloud");
    with_face = clawt_lrg_avatar(NULL, "Scout", "scout", FALSE, NULL, 34.0f,
                           FALSE);
    face = g_object_get_data(G_OBJECT(with_face), "clawt-face");
    g_assert_nonnull(face);
    g_assert_cmpint(clawt_lrg_face_get_shape(face), ==,
                    clawt_face_shape_lookup("cloud"));

    clawt_lrg_face_note("scout", "initials");
    with_disc = clawt_lrg_avatar(NULL, "Scout", "scout", FALSE, NULL, 34.0f,
                           FALSE);
    g_assert_null(g_object_get_data(G_OBJECT(with_disc), "clawt-face"));

    clawt_lrg_face_note("scout", "hexagon");
    g_assert_cmpint(clawt_lrg_face_for("scout"), ==, CLAWT_FACE_INITIALS);

    clawt_lrg_face_note("scout", NULL);
    g_assert_cmpint(clawt_lrg_face_for("scout"), ==,
                    clawt_face_resolve("scout", NULL));
}

static void
count_picked(gpointer user_data, const gchar *face, const gchar *color)
{
    (void)face;
    (void)color;
    (*(guint *)user_data)++;
}

/*
 * The picker answers in the spellings agents.face and agents.color
 * store, its preview shows the choice, and "automatic" follows the id
 * typed into the create dialog.  Building it with a saved choice calls
 * nothing: an inspector that saved on open would rewrite the YAML.
 */
static void
test_face_picker_choice(void)
{
    guint picked = 0;
    g_autoptr(LrgWidget) picker = clawt_lrg_face_picker_new(
        "scout", "Star", "#e5484d", count_picked, &picked);

    g_assert_cmpuint(picked, ==, 0);
    g_assert_cmpstr(clawt_lrg_face_picker_get_face(picker), ==, "star");
    g_assert_cmpstr(clawt_lrg_face_picker_get_color(picker), ==, "#e5484d");

    clawt_lrg_face_picker_select(picker, "CLOUD", "#22b573");
    g_assert_cmpuint(picked, ==, 1);
    g_assert_cmpstr(clawt_lrg_face_picker_get_face(picker), ==, "cloud");
    g_assert_cmpint(
        clawt_lrg_face_get_shape(clawt_lrg_face_picker_get_preview(picker)),
        ==, clawt_face_shape_lookup("cloud"));

    clawt_lrg_face_picker_select(picker, "initials", "red");
    g_assert_cmpstr(clawt_lrg_face_picker_get_face(picker), ==, "initials");
    g_assert_cmpstr(clawt_lrg_face_picker_get_color(picker), ==, "");

    /* shuffle: always a real shape and a palette colour, announced */
    {
        guint before = picked;
        guint n;

        for (n = 0; n < 20; n++) {
            clawt_lrg_face_picker_shuffle(picker);
            g_assert_cmpint(clawt_face_shape_lookup(
                                clawt_lrg_face_picker_get_face(picker)), >=, 0);
            g_assert_nonnull(clawt_color_ink(
                clawt_lrg_face_picker_get_color(picker)));
        }
        g_assert_cmpuint(picked, ==, before + 20);
    }

    clawt_lrg_face_picker_select(picker, "", NULL);
    clawt_lrg_face_picker_set_agent_id(picker, "another-agent");
    g_assert_cmpint(
        clawt_lrg_face_get_shape(clawt_lrg_face_picker_get_preview(picker)),
        ==, clawt_face_resolve("another-agent", NULL));
}

/*
 * A message's mark -- the interrupted notice, the steered one -- wraps
 * its sentence inside the transcript.  The explanation was a one-line
 * label, which ran off the right edge of a window of ordinary width.
 */
static void
test_a_message_mark_wraps_inside_the_transcript(void)
{
    const gchar *sentences[] = { clawt_message_interrupted_tooltip(),
                                 clawt_message_steered_tooltip("delivered"),
                                 NULL };
    guint i;

    for (i = 0; sentences[i] != NULL; i++) {
        g_autoptr(LrgWidget) agent_side = NULL;
        g_autoptr(LrgWidget) user_side = NULL;

        agent_side = in_slot(clawt_lrg_message_mark("interrupted", "warn",
                                                    sentences[i], FALSE,
                                                    44.0f),
                             360.0f, 400.0f);
        user_side = in_slot(clawt_lrg_message_mark("steered", "neutral",
                                                   sentences[i], TRUE,
                                                   44.0f),
                            360.0f, 400.0f);

        g_assert_null(first_past(agent_side, 360.0f));
        g_assert_null(first_past(user_side, 360.0f));
        g_assert_null(first_overdrawn(agent_side));
        g_assert_null(first_overdrawn(user_side));
    }

    /* the one-line label it replaces does run off -- the bug, seen */
    {
        g_autoptr(LrgWidget) old = in_slot(
            clawt_lrg_label(clawt_message_interrupted_tooltip(), "caption"),
            360.0f, 400.0f);

        g_assert_nonnull(first_overdrawn(old));
    }
}

/*
 * `:jo` in the composer offers emoji (0.83.0); choosing one replaces the
 * `:partial`; a time or a lone colon offers nothing.
 */
static void
test_shortcode_completion(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;
    g_autofree gchar *picked = NULL;

    (void)data;
    clawt_lrg_show_page(app, CLAWT_PAGE_CHAT);
    drain(app);

    g_assert_cmpuint(clawt_lrg_chat_debug_type(app, "at 12:30", NULL), ==, 0);
    g_assert_cmpuint(clawt_lrg_chat_debug_type(app, "nice :j", NULL), ==, 0);
    g_assert_cmpuint(clawt_lrg_chat_debug_type(app, "nice :joy", NULL), >, 0);

    picked = clawt_lrg_chat_debug_pick(app, 0);
    g_assert_cmpstr(picked, ==, "nice \360\237\230\202");

    clawt_lrg_chat_debug_type(app, "", NULL);
}

/*
 * Reactions under a message (0.83.0): one chip per emoji, and a caption
 * naming who, since lrg has no tooltips; none at all without reactions.
 */
static void
test_reactions_row(Fixture *fixture, gconstpointer data)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *caption = NULL;
    g_autofree gchar *none = NULL;

    (void)data;
    g_assert_true(json_parser_load_from_data(parser,
        "[{\"from\":\"user\",\"emoji\":\"\360\237\221\215\",\"ts\":1},"
        "{\"from\":\"kudu\",\"emoji\":\"\360\237\221\215\",\"ts\":2},"
        "{\"from\":\"kudu\",\"emoji\":\"\360\237\216\211\",\"ts\":3}]", -1, NULL));

    g_assert_cmpuint(clawt_lrg_chat_debug_reactions(fixture->app,
        json_parser_get_root(parser), &caption), ==, 2);
    g_assert_cmpstr(caption, ==, "\360\237\221\215 2 (user, kudu)  \360\237\216\211 1 (kudu)");

    g_assert_cmpuint(clawt_lrg_chat_debug_reactions(fixture->app, NULL, &none), ==, 0);
    g_assert_null(none);
}

/* A chart fixture from tests/fixtures/usage-chart/ (json_node_unref) */
static JsonNode *
spend_fixture(const gchar *name)
{
    g_autofree gchar *path = g_build_filename(CLAWT_TEST_FIXTURES,
                                              "usage-chart", name, NULL);
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(GError) error = NULL;

    if (!json_parser_load_from_file(parser, path, &error))
        g_error("%s: %s", path, error->message);

    return json_node_copy(json_parser_get_root(parser));
}

/*
 * The Spend page drawn from real replies -- every view, with its trend
 * -- fits the window wide and at the minimum.  The disconnected walk in
 * every-page-fits only ever sees "Reading the ledger", and the rows (a
 * name, a bar, a cost and a share, or a set's dots) are what could run
 * off a narrow window.
 */
static void
test_spend_page_fits_with_charts(Fixture *fixture, gconstpointer data)
{
    static const gchar *const cases[][3] = {
        { "tags",       "reply-tag.json",       "reply-day-tag.json" },
        { "agents",     "reply-agent.json",     "reply-day-agent.json" },
        { "agent-tags", "reply-agent-tag.json", "reply-day.json" },
        { "models",     "reply-model.json",     "reply-day.json" },
        { "origins",    "reply-origin.json",    "reply-day-tag-ten.json" }
    };
    ClawtLrgApp *app = fixture->app;
    g_autoptr(JsonNode) nothing = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    guint i;

    (void)data;
    clawt_lrg_show_page(app, CLAWT_PAGE_SPEND);
    drain(app);

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(JsonNode) breakdown = spend_fixture(cases[i][1]);
        g_autoptr(JsonNode) trend = spend_fixture(cases[i][2]);
        LrgWidget *past;

        /* the cards, the trend and the breakdown, and a note if any */
        g_assert_cmpuint(clawt_lrg_spend_debug_show(app, cases[i][0],
                                                    breakdown, trend),
                         >=, 3);

        resize_to(app, 1600.0f, 900.0f);
        past = first_past(LRG_WIDGET(app->canvas), 1600.0f);
        if (past != NULL)
            g_error("spend %s: a %s ends at %.0f in a 1600-wide window",
                    cases[i][0], G_OBJECT_TYPE_NAME(past),
                    lrg_widget_get_world_x(past) + lrg_widget_get_width(past));

        resize_to(app, (gfloat)CLAWT_LRG_MIN_WIDTH,
                  (gfloat)CLAWT_LRG_MIN_HEIGHT);
        past = first_past(LRG_WIDGET(app->canvas),
                          (gfloat)CLAWT_LRG_MIN_WIDTH);
        if (past != NULL)
            g_error("spend %s: a %s ends at %.0f after shrinking to %d",
                    cases[i][0], G_OBJECT_TYPE_NAME(past),
                    lrg_widget_get_world_x(past) + lrg_widget_get_width(past),
                    CLAWT_LRG_MIN_WIDTH);
    }

    /* nothing spent is one sentence, not a page of empty axes */
    g_assert_true(json_parser_load_from_data(parser,
        "{\"by\": \"tag\", \"groups\": [], \"tags\": [],"
        " \"total\": {\"turns\": 0, \"cost_micros\": 0},"
        " \"media\": {\"calls\": 0}}", -1, NULL));
    nothing = json_node_copy(json_parser_get_root(parser));
    g_assert_cmpuint(clawt_lrg_spend_debug_show(app, "tags", nothing, NULL),
                     ==, 1);

    resize_to(app, 1280.0f, 800.0f);
}

/* A verification card as decision.list sends it (VENTURE #716). */
static JsonArray *
verify_listing(const gchar *state, gboolean with_emoji)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *json = g_strdup_printf(
        "[{\"id\":\"mxv-lrg\",\"agent\":\"chief\","
        "\"kind\":\"matrix_verification\",\"question\":\"q\","
        "\"options\":%s,\"verification\":{\"id\":\"flow-lrg\","
        "\"state\":\"%s\",\"other_user\":\"@x <b>**evil**</b>:y\","
        "\"other_device\":\"[DEV](http://e)\",\"we_started\":true%s,"
        "\"decimals\":[1234,5678,9012]}}]",
        with_emoji ? "[\"Match\",\"Does not match\",\"Cancel\"]"
                   : "[\"Cancel\"]",
        state,
        with_emoji
            ? ",\"emoji\":[{\"symbol\":\"\xf0\x9f\x90\xb6\",\"name\":\"Dog\"},"
              "{\"symbol\":\"\xf0\x9f\x9a\x80\",\"name\":\"Rocket\"},"
              "{\"symbol\":\"\xf0\x9f\x8e\xb8\",\"name\":\"Guitar\"},"
              "{\"symbol\":\"\xf0\x9f\x94\x91\",\"name\":\"Key\"},"
              "{\"symbol\":\"\xf0\x9f\x8c\xb5\",\"name\":\"Cactus\"},"
              "{\"symbol\":\"\xf0\x9f\x8e\x81\",\"name\":\"Gift\"},"
              "{\"symbol\":\"\xf0\x9f\x90\xa7\",\"name\":\"Penguin\"}]"
            : "");

    g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));

    return json_array_ref(json_node_get_array(json_parser_get_root(parser)));
}

/*
 * The verification prompt over whatever page is open: waiting first,
 * then the seven names and the numbers with only the offered answers,
 * the peer's id drawn exactly as sent (no markdown made of it), and
 * gone again -- with the outcome said -- when the card settles.
 */
static void
test_verify_prompt(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;
    g_autoptr(JsonArray) waiting = verify_listing("ready", FALSE);
    g_autoptr(JsonArray) sas = verify_listing("sas", TRUE);
    static const gchar *const names[] = {
        "Dog", "Rocket", "Guitar", "Key", "Cactus", "Gift", "Penguin"
    };
    guint popups = lrg_canvas_get_popup_count(app->canvas);
    guint i;

    clawt_lrg_verify_prompt_take_list(app, waiting);
    g_assert_cmpuint(lrg_canvas_get_popup_count(app->canvas), ==, popups + 1);
    g_assert_true(shows(app, "Verify chief with @x <b>**evil**</b>:y, "
                             "device [DEV](http://e)"));
    g_assert_true(shows(app, "waiting for the emoji"));
    g_assert_false(shows(app, "Does not match"));

    /* the emoji arrive: the same modal, redrawn, not a second one */
    clawt_lrg_verify_prompt_take_list(app, sas);
    g_assert_cmpuint(lrg_canvas_get_popup_count(app->canvas), ==, popups + 1);

    for (i = 0; i < G_N_ELEMENTS(names); i++)
        g_assert_true(shows(app, names[i]));

    g_assert_true(shows(app, "1234 5678 9012"));
    g_assert_true(shows(app, "Match"));
    g_assert_true(shows(app, "Does not match"));
    g_assert_false(shows(app, "Accept"));

    clawt_lrg_verify_prompt_take_settled(app, "mxv-lrg", "verified");
    drain(app);
    g_assert_false(shows(app, "Penguin"));
}

/* A line for each call that is on, and nothing at all when none is. */
static void
test_calls_that_are_on(Fixture *fixture, gconstpointer data)
{
    ClawtLrgApp *app = fixture->app;
    g_autoptr(JsonNode) calls = json_from_string(
        "[{\"call\":\"c1\",\"agent\":\"beta\",\"room\":\"session:beta:c\","
        "\"sid\":\"c\",\"session\":\"Call 26 Dec\",\"state\":\"live\",\"muted\":true,"
        "\"started_at\":0},{\"call\":\"c2\",\"agent\":\"gone\","
        "\"state\":\"ended\"}]", NULL);
    g_autoptr(JsonNode) rings = json_from_string(
        "[{\"ring\":\"r1\",\"agent\":\"beta\",\"state\":\"ringing\","
        "\"reason\":\"the shed burns\"},{\"ring\":\"r2\","
        "\"agent\":\"gone\",\"state\":\"missed\"}]", NULL);
    LrgWidget *box = clawt_lrg_vbox(6.0f);
    LrgContainer *line;

    clawt_lrg_take(app->root, box);
    g_assert_cmpuint(clawt_lrg_calls_draw(app, box, NULL,
                                          json_node_get_array(calls)), ==, 1);
    g_assert_true(lrg_widget_get_visible(box));
    g_assert_true(shows(app, "On a call with beta (muted)"));
    g_assert_false(shows(app, "gone"));
    g_assert_true(shows(app, "Read along"));
    g_assert_true(shows(app, "Hang up"));

    /* Reading along is the agent's own chat page, on that session. */
    line = LRG_CONTAINER(lrg_container_get_children(LRG_CONTAINER(box))->data);
    clawt_lrg_show_page(app, CLAWT_PAGE_TASKS);
    g_signal_emit_by_name(
        g_list_nth_data(lrg_container_get_children(line), 1), "clicked");
    g_assert_cmpint(app->page, ==, CLAWT_PAGE_CHAT);
    g_assert_cmpstr(app->agent_id, ==, "beta");

    /* One that is calling says why, and where to answer. */
    g_assert_cmpuint(clawt_lrg_calls_draw(app, box,
                                          json_node_get_array(rings), NULL),
                     ==, 1);
    g_assert_true(shows(app, "beta is calling you: the shed burns"));
    g_assert_true(shows(app, "clawtilla call answer"));
    g_assert_true(shows(app, "Decline"));
    g_assert_false(shows(app, "gone"));

    g_assert_cmpuint(clawt_lrg_calls_draw(app, box, NULL, NULL), ==, 0);
    g_assert_false(lrg_widget_get_visible(box));
}

/*
 * A page is laid out when it is added and not for every line of it: the
 * agent page wrapped its text thousands of times and took seconds.
 */
static void
test_a_page_is_laid_out_once(void)
{
    LrgWidget *place = clawt_lrg_vbox(4.0f);
    LrgWidget *body = clawt_lrg_vbox(4.0f);
    LrgWidget *lines[3];
    guint i;

    lrg_widget_set_size(place, 300.0f, 600.0f);
    lrg_widget_set_size(body, 300.0f, 0.0f);

    clawt_lrg_build_begin();
    clawt_lrg_build_begin();
    for (i = 0; i < G_N_ELEMENTS(lines); i++) {
        lines[i] = clawt_lrg_label("a line", NULL);
        clawt_lrg_take(body, lines[i]);
        g_assert_cmpfloat(lrg_widget_get_y(lines[i]), ==, 0.0f);
    }
    clawt_lrg_build_end();
    clawt_lrg_take(body, clawt_lrg_label("still building", NULL));
    g_assert_cmpfloat(lrg_widget_get_y(lines[2]), ==, 0.0f);
    clawt_lrg_build_end();

    clawt_lrg_take(place, body);
    lrg_widget_layout(place);
    g_assert_cmpfloat(lrg_widget_get_y(lines[1]), >, 0.0f);
    g_assert_cmpfloat(lrg_widget_get_y(lines[2]), >,
                      lrg_widget_get_y(lines[1]));
    g_object_unref(place);
}

int
main(int argc, char *argv[])
{
    gint result;

    /* before g_test_init(): the XDG getters cache on first use */
    scratch = g_dir_make_tmp("clawt-lrgui-widgets-XXXXXX", NULL);
    g_setenv("XDG_CONFIG_HOME", scratch, TRUE);
    g_setenv("XDG_DATA_HOME", scratch, TRUE);
    g_setenv("XDG_CACHE_HOME", scratch, TRUE);

    g_test_init(&argc, &argv, NULL);

    g_test_add("/lrgui/widgets/start-notice-stays-up", Fixture, NULL,
               fixture_set_up, test_start_notice_stays_up, fixture_tear_down);
    g_test_add("/lrgui/widgets/ordinary-toast-default", Fixture, NULL,
               fixture_set_up, test_ordinary_toast_default, fixture_tear_down);
    g_test_add("/lrgui/widgets/every-page", Fixture, NULL, fixture_set_up,
               test_every_page_builds_and_lays_out, fixture_tear_down);
    g_test_add("/lrgui/widgets/reactions-row", Fixture, NULL, fixture_set_up,
               test_reactions_row, fixture_tear_down);
    g_test_add("/lrgui/widgets/shortcode-completion", Fixture, NULL,
               fixture_set_up, test_shortcode_completion, fixture_tear_down);
    g_test_add("/lrgui/widgets/every-page-fits", Fixture, NULL, fixture_set_up,
               test_every_page_fits_the_window, fixture_tear_down);
    g_test_add("/lrgui/widgets/spend-page-fits-with-charts", Fixture, NULL,
               fixture_set_up, test_spend_page_fits_with_charts,
               fixture_tear_down);
    g_test_add("/lrgui/widgets/sidebar-toggle", Fixture, NULL, fixture_set_up,
               test_sidebar_toggles_and_drawers, fixture_tear_down);
    g_test_add("/lrgui/widgets/section-tabs", Fixture, NULL, fixture_set_up,
               test_section_tabs_walk_the_library, fixture_tear_down);
    g_test_add("/lrgui/widgets/disconnected", Fixture, NULL, fixture_set_up,
               test_disconnected_says_so_once, fixture_tear_down);
    g_test_add("/lrgui/widgets/federation-peer-rows", Fixture, NULL, fixture_set_up,
               test_federation_peer_rows, fixture_tear_down);
    g_test_add("/lrgui/widgets/settings-pages", Fixture, NULL, fixture_set_up,
               test_every_settings_page_builds, fixture_tear_down);
    g_test_add("/lrgui/widgets/dialogs", Fixture, NULL, fixture_set_up,
               test_dialogs_open, fixture_tear_down);
    g_test_add("/lrgui/widgets/verify-prompt", Fixture, NULL, fixture_set_up,
               test_verify_prompt, fixture_tear_down);
    g_test_add("/lrgui/widgets/appearance-live", Fixture, NULL, fixture_set_up,
               test_appearance_applies_live, fixture_tear_down);

    g_test_add("/lrgui/widgets/typing-a-slash-stays-quick", Fixture, NULL,
               fixture_set_up, test_typing_a_slash_stays_quick, fixture_tear_down);

    g_test_add("/lrgui/widgets/calls", Fixture, NULL, fixture_set_up,
               test_calls_that_are_on, fixture_tear_down);
    g_test_add("/lrgui/widgets/flow-switch", Fixture, NULL, fixture_set_up,
               test_the_flow_switch_does_not_crash, fixture_tear_down);
    g_test_add_func("/lrgui/widgets/flow-row-fits-its-height",
                    test_a_flow_row_fits_its_height);
    g_test_add_func("/lrgui/widgets/skill-tile-keeps-text-inside",
                    test_a_skill_tile_keeps_its_text_inside);
    g_test_add_func("/lrgui/widgets/message-mark-wraps",
                    test_a_message_mark_wraps_inside_the_transcript);
    g_test_add_func("/lrgui/widgets/escaped-lines-no-backslashes",
                    test_escaped_lines_draw_without_backslashes);
    g_test_add_func("/lrgui/widgets/face-follows-the-pointer",
                    test_face_follows_the_pointer);
    g_test_add_func("/lrgui/widgets/avatar-draws-the-noted-face",
                    test_avatar_draws_the_noted_face);
    g_test_add_func("/lrgui/widgets/a-page-is-laid-out-once",
                    test_a_page_is_laid_out_once);
    g_test_add_func("/lrgui/widgets/face-picker-choice",
                    test_face_picker_choice);

    result = g_test_run();

    g_clear_pointer(&shared, clawt_lrg_app_free);
    clawt_test_remove_tree(scratch);
    g_free(scratch);

    return result;
}
