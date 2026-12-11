/*
 * gtk-zoom.c - App-wide zoom for the GTK client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * One CssProvider at USER priority sets the root font size.  Avatars
 * remember the pixel size they were built at and are resized from that,
 * so a second zoom does not compound.  Shortcuts are global on the
 * window.  Ctrl+scroll is a capture-phase controller: over the office
 * canvas it is left for the office, and everywhere else it zooms the
 * app.  The preference write is the shared model's debounced worker.
 */

#include "clawt-window-private.h"
#include "clawt-gtk-face.h"

#include "../clawt-zoom.h"

#define ZOOM_BASE_KEY "clawt-zoom-base"
#define ZOOM_BOUND_KEY "clawt-zoom-bound"
#define ZOOM_SCALE_KEY "clawt-zoom-scale"
#define ZOOM_LABEL_KEY "clawt-zoom-label"

/* A touchpad reports logical pixels, not notches.  One mouse notch is
 * about this many pixels, so a flick accumulates instead of jumping
 * the whole table.  Wheel units are already notches and are not scaled. */
#define ZOOM_SURFACE_PX_PER_NOTCH (32.0)

static ClawtZoom       *process_zoom = NULL;
static GtkCssProvider  *zoom_provider = NULL;
static GSList          *bound_windows = NULL;
static gboolean         zoom_syncing = FALSE;
static gboolean         load_started = FALSE;

gdouble
clawt_gtk_zoom_factor(void)
{
    if (process_zoom == NULL)
        return 1.0;

    return clawt_zoom_get_factor(process_zoom);
}

static void
ensure_zoom(void)
{
    if (process_zoom == NULL)
        process_zoom = clawt_zoom_new();
}

static void
ensure_provider(GtkWidget *widget)
{
    GdkDisplay *display;

    if (zoom_provider != NULL || widget == NULL)
        return;

    display = gtk_widget_get_display(widget);
    zoom_provider = gtk_css_provider_new();
    gtk_style_context_add_provider_for_display(
        display, GTK_STYLE_PROVIDER(zoom_provider),
        GTK_STYLE_PROVIDER_PRIORITY_USER);
}

static void
apply_css(GtkWidget *widget)
{
    gint percent = clawt_zoom_get_percent(process_zoom);
    g_autofree gchar *css = NULL;

    ensure_provider(widget);

    if (zoom_provider == NULL)
        return;

    /* At 100% the sheet is empty, so the desktop font and the px
     * structure rules stay exactly as they are. */
    if (percent == 100) {
        gtk_css_provider_load_from_string(zoom_provider, "");
        return;
    }

    css = g_strdup_printf(
        ".clawt-root { font-size: %d%%; }\n"
        ".clawt-root image:not(.clawt-avatar) { -gtk-icon-size: 1em; }\n"
        ".clawt-root .clawt-bubble { padding: 0.57em 0.86em; }\n"
        ".clawt-root .clawt-badge { padding: 0.15em 0.5em; }\n"
        ".clawt-root .clawt-navigation-button { min-height: 2.4em; }\n",
        percent);
    gtk_css_provider_load_from_string(zoom_provider, css);
}

static void
scale_avatars(GtkWidget *widget, gdouble factor)
{
    gpointer base;
    GtkWidget *child;

    if (widget == NULL)
        return;

    base = g_object_get_data(G_OBJECT(widget), ZOOM_BASE_KEY);

    if (base != NULL) {
        gint px = GPOINTER_TO_INT(base);
        gint sized = (gint)((gdouble)px * factor + 0.5);

        if (sized < 1)
            sized = 1;

        if (ADW_IS_AVATAR(widget))
            adw_avatar_set_size(ADW_AVATAR(widget), sized);
        else if (CLAWT_GTK_IS_FACE(widget))
            clawt_gtk_face_set_size(CLAWT_GTK_FACE(widget), sized);
    }

    for (child = gtk_widget_get_first_child(widget);
         child != NULL;
         child = gtk_widget_get_next_sibling(child))
        scale_avatars(child, factor);
}

static void
sync_window_controls(ClawtWindow *self)
{
    GtkWidget *scale = g_object_get_data(G_OBJECT(self), ZOOM_SCALE_KEY);
    GtkWidget *label = g_object_get_data(G_OBJECT(self), ZOOM_LABEL_KEY);
    g_autofree gchar *text = NULL;

    if (scale == NULL)
        return;

    zoom_syncing = TRUE;
    gtk_range_set_value(GTK_RANGE(scale), clawt_zoom_get_index(process_zoom));
    zoom_syncing = FALSE;

    if (label == NULL)
        return;

    text = g_strdup_printf("%d%%", clawt_zoom_get_percent(process_zoom));
    gtk_label_set_text(GTK_LABEL(label), text);
}

static void
apply_zoom(ClawtWindow *toast_window, gboolean toast, gboolean save)
{
    GSList *link;
    gdouble factor;

    if (process_zoom == NULL)
        return;

    factor = clawt_zoom_get_factor(process_zoom);
    apply_css(toast_window != NULL ? GTK_WIDGET(toast_window)
                                   : (bound_windows != NULL
                                      ? GTK_WIDGET(bound_windows->data)
                                      : NULL));

    for (link = bound_windows; link != NULL; link = link->next) {
        ClawtWindow *window = link->data;

        scale_avatars(GTK_WIDGET(window), factor);
        sync_window_controls(window);
    }

    if (toast && toast_window != NULL) {
        g_autofree gchar *text =
            g_strdup_printf("%d%%", clawt_zoom_get_percent(process_zoom));

        clawt_window_toast(toast_window, text);
    }

    if (save)
        clawt_zoom_save_soon(process_zoom);
}

static void
on_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
    gint percent;

    (void)source;
    (void)user_data;

    percent = clawt_zoom_load_finish(result, NULL);

    if (percent < 0)
        percent = 100;

    if (process_zoom == NULL)
        return;

    clawt_zoom_set_percent(process_zoom, percent);
    apply_zoom(NULL, FALSE, FALSE);
}

static void
user_changed(ClawtWindow *self)
{
    apply_zoom(self, TRUE, TRUE);
}

static gboolean
on_zoom_in(GtkWidget *widget, GVariant *args, gpointer user_data)
{
    ClawtWindow *self = user_data;
    gint before;

    (void)widget;
    (void)args;

    before = clawt_zoom_get_percent(process_zoom);
    clawt_zoom_zoom_in(process_zoom);

    if (clawt_zoom_get_percent(process_zoom) != before)
        user_changed(self);

    return TRUE;
}

static gboolean
on_zoom_out(GtkWidget *widget, GVariant *args, gpointer user_data)
{
    ClawtWindow *self = user_data;
    gint before;

    (void)widget;
    (void)args;

    before = clawt_zoom_get_percent(process_zoom);
    clawt_zoom_zoom_out(process_zoom);

    if (clawt_zoom_get_percent(process_zoom) != before)
        user_changed(self);

    return TRUE;
}

static gboolean
on_zoom_reset(GtkWidget *widget, GVariant *args, gpointer user_data)
{
    ClawtWindow *self = user_data;
    gint before;

    (void)widget;
    (void)args;

    before = clawt_zoom_get_percent(process_zoom);
    clawt_zoom_reset(process_zoom);

    if (clawt_zoom_get_percent(process_zoom) != before)
        user_changed(self);

    return TRUE;
}

static void
add_key(GtkShortcutController *controller, guint keyval,
        GdkModifierType mods, GtkShortcutFunc func, gpointer user_data)
{
    GtkShortcut *shortcut = gtk_shortcut_new(
        gtk_keyval_trigger_new(keyval, mods),
        gtk_callback_action_new(func, user_data, NULL));

    gtk_shortcut_controller_add_shortcut(controller, shortcut);
}

static gboolean
widget_is_office(GtkWidget *widget)
{
    while (widget != NULL) {
        if (gtk_widget_has_css_class(widget, "clawt-office-canvas") ||
            gtk_widget_has_css_class(widget, "office-picture"))
            return TRUE;

        widget = gtk_widget_get_parent(widget);
    }

    return FALSE;
}

static gboolean
on_scroll(GtkEventControllerScroll *controller, gdouble dx, gdouble dy,
          gpointer user_data)
{
    ClawtWindow *self = user_data;
    GtkEventController *base = GTK_EVENT_CONTROLLER(controller);
    GdkModifierType state = 0;
    GdkEvent *event;
    double x;
    double y;
    gint before;
    gdouble delta;

    (void)dx;

    /* GTK 4.22 returns the mask.  Zero means there is no current event. */
    state = gtk_event_controller_get_current_event_state(base);

    if ((state & GDK_CONTROL_MASK) == 0 || (state & GDK_ALT_MASK) != 0)
        return FALSE;

    event = gtk_event_controller_get_current_event(base);

    if (event != NULL && gdk_event_get_position(event, &x, &y)) {
        GtkWidget *picked = gtk_widget_pick(GTK_WIDGET(self), x, y,
                                            GTK_PICK_DEFAULT);

        /* The office canvas has its own zoom.  Leaving the event lets
         * that controller take it.  Keys still zoom the app. */
        if (widget_is_office(picked))
            return FALSE;
    }

    if (gtk_event_controller_scroll_get_unit(controller) ==
        GDK_SCROLL_UNIT_SURFACE)
        dy /= ZOOM_SURFACE_PX_PER_NOTCH;

    /* GDK's positive dy points down the page, which is zoom out. */
    delta = -dy;
    before = clawt_zoom_get_percent(process_zoom);
    clawt_zoom_scroll(process_zoom, delta);

    if (clawt_zoom_get_percent(process_zoom) != before)
        user_changed(self);

    return TRUE;
}

static void
on_window_gone(gpointer data, GObject *object)
{
    (void)data;
    bound_windows = g_slist_remove(bound_windows, object);
}

void
clawt_gtk_bind_zoom(ClawtWindow *self)
{
    GtkEventController *shortcuts;
    GtkEventController *scroll;

    g_return_if_fail(self != NULL);

    ensure_zoom();
    gtk_widget_add_css_class(GTK_WIDGET(self), "clawt-root");

    if (g_object_get_data(G_OBJECT(self), ZOOM_BOUND_KEY) != NULL)
        return;

    g_object_set_data(G_OBJECT(self), ZOOM_BOUND_KEY, GINT_TO_POINTER(TRUE));
    bound_windows = g_slist_prepend(bound_windows, self);
    g_object_weak_ref(G_OBJECT(self), on_window_gone, NULL);

    shortcuts = gtk_shortcut_controller_new();
    gtk_shortcut_controller_set_scope(GTK_SHORTCUT_CONTROLLER(shortcuts),
                                      GTK_SHORTCUT_SCOPE_GLOBAL);
    add_key(GTK_SHORTCUT_CONTROLLER(shortcuts), GDK_KEY_equal,
            GDK_CONTROL_MASK | GDK_SHIFT_MASK, on_zoom_in, self);
    add_key(GTK_SHORTCUT_CONTROLLER(shortcuts), GDK_KEY_equal,
            GDK_CONTROL_MASK, on_zoom_in, self);
    add_key(GTK_SHORTCUT_CONTROLLER(shortcuts), GDK_KEY_KP_Add,
            GDK_CONTROL_MASK, on_zoom_in, self);
    add_key(GTK_SHORTCUT_CONTROLLER(shortcuts), GDK_KEY_minus,
            GDK_CONTROL_MASK, on_zoom_out, self);
    add_key(GTK_SHORTCUT_CONTROLLER(shortcuts), GDK_KEY_KP_Subtract,
            GDK_CONTROL_MASK, on_zoom_out, self);
    add_key(GTK_SHORTCUT_CONTROLLER(shortcuts), GDK_KEY_0,
            GDK_CONTROL_MASK, on_zoom_reset, self);
    add_key(GTK_SHORTCUT_CONTROLLER(shortcuts), GDK_KEY_KP_0,
            GDK_CONTROL_MASK, on_zoom_reset, self);
    gtk_widget_add_controller(GTK_WIDGET(self), shortcuts);

    scroll = gtk_event_controller_scroll_new(
        GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    gtk_event_controller_set_propagation_phase(scroll, GTK_PHASE_CAPTURE);
    g_signal_connect(scroll, "scroll", G_CALLBACK(on_scroll), self);
    gtk_widget_add_controller(GTK_WIDGET(self), scroll);

    apply_zoom(NULL, FALSE, FALSE);

    if (!load_started) {
        load_started = TRUE;
        clawt_zoom_load_async(process_zoom, on_loaded, NULL);
    }
}

static void
on_scale_changed(GtkRange *range, gpointer user_data)
{
    ClawtWindow *self = user_data;
    gint before;

    if (zoom_syncing || process_zoom == NULL)
        return;

    before = clawt_zoom_get_percent(process_zoom);
    clawt_zoom_set_index(process_zoom, (guint)gtk_range_get_value(range));

    if (clawt_zoom_get_percent(process_zoom) == before)
        return;

    user_changed(self);
}

static void
on_reset_clicked(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    gint before;

    (void)button;

    if (process_zoom == NULL)
        return;

    before = clawt_zoom_get_percent(process_zoom);
    clawt_zoom_reset(process_zoom);

    if (clawt_zoom_get_percent(process_zoom) == before)
        return;

    user_changed(self);
}

static void
on_scale_destroy(GtkWidget *scale, gpointer user_data)
{
    ClawtWindow *self = user_data;

    if (g_object_get_data(G_OBJECT(self), ZOOM_SCALE_KEY) == scale) {
        g_object_set_data(G_OBJECT(self), ZOOM_SCALE_KEY, NULL);
        g_object_set_data(G_OBJECT(self), ZOOM_LABEL_KEY, NULL);
    }
}

GtkWidget *
clawt_gtk_build_zoom_group(ClawtWindow *self)
{
    GtkWidget *group = adw_preferences_group_new();
    GtkWidget *row = adw_action_row_new();
    GtkWidget *scale;
    GtkWidget *label;
    GtkWidget *reset;
    guint last;

    ensure_zoom();
    last = clawt_zoom_n_steps() - 1;

    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Zoom");
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(group),
        "Text, avatars, icons and spacing, on this machine. "
        "Ctrl+scroll zooms. Ctrl+0 returns to 100%.");

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Level");
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(row),
        "Kept in ui-zoom.yaml, not in the daemon config.");

    scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, last, 1);
    gtk_widget_set_size_request(scale, 160, -1);
    gtk_widget_set_hexpand(scale, TRUE);
    gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
    gtk_range_set_value(GTK_RANGE(scale), clawt_zoom_get_index(process_zoom));

    label = gtk_label_new(NULL);
    gtk_widget_set_size_request(label, 48, -1);
    {
        g_autofree gchar *text =
            g_strdup_printf("%d%%", clawt_zoom_get_percent(process_zoom));

        gtk_label_set_text(GTK_LABEL(label), text);
    }

    reset = gtk_button_new_with_label("Reset");

    g_object_set_data(G_OBJECT(self), ZOOM_SCALE_KEY, scale);
    g_object_set_data(G_OBJECT(self), ZOOM_LABEL_KEY, label);
    g_signal_connect(scale, "destroy", G_CALLBACK(on_scale_destroy), self);
    g_signal_connect(scale, "value-changed", G_CALLBACK(on_scale_changed), self);
    g_signal_connect(reset, "clicked", G_CALLBACK(on_reset_clicked), self);

    adw_action_row_add_suffix(ADW_ACTION_ROW(row), scale);
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), label);
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), reset);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);

    return group;
}
