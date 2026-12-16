/*
 * gtk-prefs-appearance.c - Appearance
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The stylesheet this client applies, and the settings page that edits
 * it.  The two are one file because the page is a live preview: every
 * control here edits the window's ClawtAppearance and applies it at
 * once, so the code that turns one into CSS is the code the page is
 * about.
 *
 * One of the pages split out of clawt-window.c.  Everything it needs
 * from the window -- the instance struct, and the helpers more than one
 * page uses -- comes from clawt-window-private.h.
 */

#include "clawt-window-private.h"
#include "clawt-gtk-face.h"

/* ── Appearance ──────────────────────────────────────────────────── */

/*
 * The chosen code font, and the provider carrying the rest.
 *
 * File-scope because both are genuinely per-display rather than per
 * window: a GtkCssProvider is added to the GdkDisplay, and a second
 * window must not add a second copy of the same sheet. The alternative
 * -- threading an appearance pointer down to set_label_markdown() --
 * would put a parameter on a function whose whole job is one label, for
 * a value that cannot differ between two labels.
 */
static GtkCssProvider *appearance_provider = NULL;
static GtkCssProvider *structure_provider = NULL;
static GtkCssProvider *user_provider = NULL;
static gchar          *appearance_code_font = NULL;

/*
 * Structure this client draws that libadwaita has no widget for.
 *
 * Its own provider at PRIORITY_APPLICATION, below the generated
 * appearance sheet at PRIORITY_APPLICATION + 1.  The order the two are
 * added no longer decides anything, which is what the concatenation was
 * avoiding -- an explicit priority says it instead, and it says it
 * without re-parsing this constant every time somebody changes a font.
 *
 * Splitting is safe for the named colours below even though the palette
 * that defines them now lives in a different provider: a @define-color
 * is visible across the whole cascade, not only within the sheet that
 * wrote it.  Measured, because the failure mode is silent -- an
 * unresolved reference falls back to libadwaita's own value with no
 * parse error and no warning.
 *
 * Every colour is a libadwaita named colour, never a hex value.  That is
 * what makes a palette a palette swap rather than a second pass over
 * every rule here -- the Catppuccin sheet redefines `accent_bg_color`
 * and this follows it for free.
 */
static const gchar CLAWT_STRUCTURE_CSS[] =
    ".clawt-navigation-button { min-height: 34px; font-weight: 500; }\n"
    "#clawt-sidebar .navigation-sidebar > row { margin: 2px 6px; border-radius: 8px; }\n"
    "#clawt-sidebar .navigation-sidebar > row:selected { background: alpha(@accent_bg_color, 0.16); }\n"
    ".clawt-section-switcher { margin: 4px 8px; }\n"
    /* Reserve readable labels inside the independently scrolling row.
     * em follows the user's interface font instead of assuming 14px. */
    "#clawt-page-switcher { min-width: 64em; }\n"
    /*
     * A coloured caption badge -- HOST, CHIEF, a task's state.
     *
     * Bold, and the reason is the horizontal strokes.  At caption size
     * the stems of a `T` crossbar or an `F` bar cover well under a whole
     * pixel, so grayscale antialiasing draws them at partial alpha; in a
     * light accent colour on a dark row there is very little luminance
     * left to spend, and the stroke reads as *missing* rather than as
     * thin.  Rendered and compared at 1x: `HOST` loses the top of its T
     * and `CHIEF` loses the bars of its F, which is exactly how it was
     * reported.  Bold carries those stems past a whole pixel.
     *
     * Why it shows up on one machine and not the next with identical
     * software: the pixels are the same, and whether a half-covered pale
     * red pixel is visible is a question about the monitor.  So this is
     * not reproducible by asking the software what it drew -- only by
     * looking at it.
     *
     * The two neighbours already knew.  `.clawt-unread-badge` below is
     * bold, and the web client's badge has been `font-weight: 600` since
     * it was written; the plain coloured caption is the one that was
     * left at book weight.
     */
    /*
     * An allowance meter, in the tone clawt_allowance_level_tone() chose:
     * the progress bar's own accent would paint a nearly spent window in
     * the same blue as a fresh one.
     */
    ".clawt-meter > trough > progress { min-height: 8px; border-radius: 4px; }\n"
    ".clawt-meter > trough { min-height: 8px; border-radius: 4px; }\n"
    ".clawt-meter.success > trough > progress { background-color: @success_bg_color; }\n"
    ".clawt-meter.warning > trough > progress { background-color: @warning_bg_color; }\n"
    ".clawt-meter.error > trough > progress { background-color: @error_bg_color; }\n"
    /*
     * The Spend page (gtk-spend.c).  Its chart colours are the chart
     * model's and are drawn, never styled; these are only the frames
     * around them, in named colours so a palette reaches them.
     */
    ".clawt-spend-card { padding: 14px 16px; }\n"
    ".clawt-spend-section { padding: 16px 18px; }\n"
    ".clawt-spend-legend { min-height: 24px; padding: 0 8px; border-radius: 999px; }\n"
    ".clawt-spend-legend.clawt-spend-on { background-color: alpha(@accent_bg_color, 0.18); }\n"
    ".clawt-spend-row.clawt-spend-on { background-color: alpha(@accent_bg_color, 0.10); }\n"
    ".clawt-badge {\n"
    "  font-weight: bold;\n"
    "}\n"
    /*
     * Federation: the sidebar's fleet filter chips, small pills that
     * wrap; a switched-on chip in the accent.  The tier word is bold
     * for the reason .clawt-badge is: pale colour at caption size loses
     * its strokes.
     */
    ".clawt-fed-chip { min-height: 20px; padding: 0 8px; border-radius: 999px;"
    " border: 1px solid alpha(currentColor, 0.18); }\n"
    ".clawt-fed-chip:checked { background-color: alpha(@accent_bg_color, 0.18);"
    " color: @accent_color; border-color: alpha(@accent_color, 0.5); }\n"
    ".clawt-fed-tier { font-weight: bold; }\n"
    /*
     * The button around a transcript face, when there is a picture to
     * enlarge.
     *
     * Everything here is undoing what a GtkButton is: libadwaita gives
     * one a minimum size, padding and a border radius of its own, and
     * all three would move the face out of the gutter the bodies below
     * it are indented past -- the composer stands on that same line
     * through CHAT_BODY_INSET, so a few pixels here are visible as a
     * kink down the whole column.
     *
     * `min-width`/`min-height` are set to 0 rather than to the avatar's
     * size: the child already asks for exactly that, and naming 48 here
     * would be a second copy of CHAT_AVATAR in a language that cannot
     * see it change.
     */
    ".clawt-avatar-button {\n"
    "  padding: 0;\n"
    "  min-width: 0;\n"
    "  min-height: 0;\n"
    "  border-radius: 9999px;\n"
    "  background: none;\n"
    "  box-shadow: none;\n"
    "}\n"
    /*
     * The keyboard-highlighted row in a completion list.
     *
     * Not the list's own selection, which is what a click sets and what
     * inserts: arrowing through the names has to be able to pass over a
     * row without choosing it, and `::row-selected` is the accept.  So
     * the highlight is drawn here and tracked separately.
     *
     * `@accent_bg_color` rather than the theme's `:selected`, because a
     * row that looked exactly like a selected one would say the choice
     * had already been made -- which for the completion above a message
     * you are still writing is the wrong thing to say.
     */
    ".clawt-completion-active {\n"
    "  background-color: alpha(@accent_bg_color, 0.30);\n"
    "  border-radius: 6px;\n"
    "}\n"
    /*
     * The unread pill.  Filled, because everything else in that row is a
     * coloured caption: filled means for you, text means about the
     * agent.
     */
    ".clawt-unread-badge {\n"
    "  background-color: @accent_bg_color;\n"
    "  color: @accent_fg_color;\n"
    "  border-radius: 9px;\n"
    "  min-height: 18px;\n"
    "  min-width: 6px;\n"
    "  padding: 0 6px;\n"
    "  font-weight: bold;\n"
    "}\n"
    /*
     * ...and the name in bold beside it.  Colour is never the only
     * signal in this client; the state dot already holds that rule.
     */
    ".clawt-unread .title {\n"
    "  font-weight: bold;\n"
    "}\n"
    /*
     * The operator's own turns.
     *
     * 12px is libadwaita's card radius, so a bubble matches every other
     * rounded surface in the application rather than inventing one.
     * Named colours throughout, which is what makes a palette a palette
     * swap rather than a second pass over this block.
     */
    ".clawt-bubble {\n"
    "  background-color: @accent_bg_color;\n"
    "  color: @accent_fg_color;\n"
    "  border-radius: 12px;\n"
    "  padding: 8px 12px;\n"
    "}\n"
    /*
     * A run of bubbles reads as one utterance because the second and
     * later ones drop the corner nearest the one above.
     */
    ".clawt-bubble-cont {\n"
    "  border-top-right-radius: 4px;\n"
    "}\n"
    /*
     * The message times are a column, so every one of them has to be the
     * same width.
     *
     * Proportional digits make that impossible: measured against real
     * GTK 4.22 at this stylesheet's caption size, an `HH:MM` string
     * ranges from 22px of ink for 11:11 to 34px for 00:00 -- a twelve
     * pixel swing inside a rail meant to read as one straight edge.
     * Tabular figures give every one of them the same advance, and the
     * four ink right edges collapse from 34/31/22/31 to a single number.
     *
     * Purely visual, so it is a rule here rather than a call in C.
     * Where the label *sits* is not: that has to stay tied to the
     * avatar's diameter, and a value that must move in lockstep with
     * another belongs where that other one lives.
     */
    ".clawt-message-time {\n"
    "  font-feature-settings: \"tnum\" 1;\n"
    "}\n"
    /*
     * Links and inline code inside a bubble.  Without this they render
     * in the accent colour on the accent colour, which is invisible
     * rather than merely low contrast.
     */
    ".clawt-bubble .body {\n"
    "  color: @accent_fg_color;\n"
    "}\n";

/*
 * Whether this display's header bars draw minimize, maximize and close.
 *
 * Through `gtk-decoration-layout` rather than per header bar: this client
 * builds more than a dozen of them, in every page and dialog, and the
 * setting is what each one's window controls already read -- so one
 * write reaches all of them, and a header bar added later cannot forget.
 * It is also the setting a tiling user would have put in settings.ini
 * by hand, which is what this does for them.
 *
 * An empty layout either side of the colon draws no buttons.  Shown is a
 * reset rather than a write: the desktop's own layout (GNOME's
 * "appmenu:close", or a left-handed one) is what applies then, not one
 * this client made up.
 */
void
clawt_gtk_apply_window_buttons(GdkDisplay *display, ClawtWindowButtons buttons)
{
    GtkSettings *settings;

    if (display == NULL)
        return;

    settings = gtk_settings_get_for_display(display);

    if (clawt_window_buttons_shown(buttons, NULL))
        gtk_settings_reset_property(settings, "gtk-decoration-layout");
    else
        g_object_set(settings, "gtk-decoration-layout", ":", NULL);
}

/*
 * Applies fonts and colour scheme.
 *
 * Called on startup and on every change in the settings dialog, so the
 * dialog is a live preview rather than something you close and hope
 * about.
 */
/*
 * Whether faces move: the appearance's animate_faces, and the desktop's
 * own animation setting, which a person who turned animations off
 * everywhere should not have to turn off again here.  Followed live:
 * the desktop setting can change while the window is open.
 */
static ClawtAppearance *face_motion_appearance = NULL;

static void
update_face_motion(void)
{
    GtkSettings *settings = gtk_settings_get_default();
    gboolean desktop = TRUE;

    if (settings != NULL)
        g_object_get(settings, "gtk-enable-animations", &desktop, NULL);

    clawt_gtk_faces_set_animate(
        desktop && (face_motion_appearance == NULL ||
                    clawt_appearance_get_animate_faces(face_motion_appearance)));
}

static void
on_desktop_animations(GObject *settings, GParamSpec *pspec, gpointer data)
{
    (void)settings;
    (void)pspec;
    (void)data;

    update_face_motion();
}

static void
apply_face_motion(ClawtAppearance *appearance)
{
    static gboolean watching = FALSE;
    GtkSettings *settings = gtk_settings_get_default();

    face_motion_appearance = appearance;

    if (!watching && settings != NULL) {
        g_signal_connect(settings, "notify::gtk-enable-animations",
                         G_CALLBACK(on_desktop_animations), NULL);
        watching = TRUE;
    }

    update_face_motion();
}

/*
 * The person's own stylesheet, ~/.config/clawtilla/style.css.
 *
 * PRIORITY_USER is what makes it worth having: a bare `.clawt-thing`
 * there beats an `#id.clawt-thing` in either sheet above, so a rule can
 * be overridden without having to out-specify code somebody else wrote.
 * Absent file, nothing loaded and nothing said -- not having one is the
 * normal case, not a misconfiguration.
 *
 * It used to be tested and loaded by path inside
 * clawt_gtk_apply_appearance(), on the UI thread, on every appearance
 * change while it was absent: a home directory on a slow or network
 * filesystem froze the window each time a font was picked (VENTURE
 * #414).  Now a worker reads it and the UI thread only parses the text it
 * is handed.  It is re-read when the monitor says the file changed, so an
 * edit is picked up live instead of at the next start.
 */
static gboolean      user_css_started = FALSE;
static gboolean      user_css_loading = FALSE;
static gboolean      user_css_again   = FALSE;
static GFileMonitor *user_css_monitor = NULL;

static void user_css_reload(void);

static void
user_css_apply(const gchar *text)
{
    GdkDisplay *display = gdk_display_get_default();

    if (display == NULL)
        return;

    if (text == NULL) {
        /* Deleted since it was loaded: take its rules away with it. */
        if (user_provider != NULL) {
            gtk_style_context_remove_provider_for_display(
                display, GTK_STYLE_PROVIDER(user_provider));
            g_clear_object(&user_provider);
        }

        return;
    }

    if (user_provider == NULL) {
        user_provider = gtk_css_provider_new();
        gtk_style_context_add_provider_for_display(
            display, GTK_STYLE_PROVIDER(user_provider),
            GTK_STYLE_PROVIDER_PRIORITY_USER);
    }

    gtk_css_provider_load_from_string(user_provider, text);
}

static void
on_user_css_changed(GFileMonitor      *monitor,
                    GFile             *file,
                    GFile             *other,
                    GFileMonitorEvent  event,
                    gpointer           data)
{
    (void)monitor;
    (void)file;
    (void)other;
    (void)data;

    switch (event) {
    case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT:
    case G_FILE_MONITOR_EVENT_CREATED:
    case G_FILE_MONITOR_EVENT_DELETED:
    case G_FILE_MONITOR_EVENT_MOVED_IN:
    case G_FILE_MONITOR_EVENT_MOVED_OUT:
    case G_FILE_MONITOR_EVENT_RENAMED:
        user_css_reload();
        break;
    case G_FILE_MONITOR_EVENT_CHANGED:
    case G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED:
    case G_FILE_MONITOR_EVENT_PRE_UNMOUNT:
    case G_FILE_MONITOR_EVENT_UNMOUNTED:
    case G_FILE_MONITOR_EVENT_MOVED:
        /* CHANGED comes per write; CHANGES_DONE_HINT closes the burst. */
        break;
    }
}

static void
on_user_css_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autofree gchar *text = NULL;
    g_autoptr(GError) error = NULL;

    (void)source;
    (void)data;

    text = clawt_appearance_load_user_css_finish(result, &error);
    user_css_loading = FALSE;

    /* An unreadable file keeps whatever sheet was last read from it. */
    if (error != NULL)
        g_warning("style.css: %s", error->message);
    else
        user_css_apply(text);

    /*
     * Watched only after the first read has come back, so a window never
     * waits on the filesystem to open: the watch is registered once, and
     * by then the worker has already been through the same directory.
     */
    if (user_css_monitor == NULL) {
        g_autofree gchar *path = clawt_appearance_user_css_path();
        g_autoptr(GFile) file = g_file_new_for_path(path);
        g_autoptr(GError) watch_error = NULL;

        user_css_monitor = g_file_monitor_file(file,
                                               G_FILE_MONITOR_WATCH_MOVES,
                                               NULL, &watch_error);

        if (user_css_monitor != NULL)
            g_signal_connect(user_css_monitor, "changed",
                             G_CALLBACK(on_user_css_changed), NULL);
        else
            g_debug("style.css: not watched: %s", watch_error->message);
    }

    /* A change that arrived mid-read is read again, once. */
    if (user_css_again) {
        user_css_again = FALSE;
        user_css_reload();
    }
}

static void
user_css_reload(void)
{
    if (user_css_loading) {
        user_css_again = TRUE;
        return;
    }

    user_css_loading = TRUE;
    clawt_appearance_load_user_css_async(NULL, NULL, on_user_css_loaded,
                                         NULL);
}

void
clawt_gtk_apply_appearance(ClawtAppearance *appearance)
{
    GdkDisplay *display = gdk_display_get_default();
    g_autofree gchar *css = NULL;
    AdwStyleManager *style = adw_style_manager_get_default();

    if (appearance == NULL || display == NULL)
        return;

    apply_face_motion(appearance);

    /*
     * The scheme first, and asked for rather than switched on, so a
     * palette added later needs no case here.  A palette still sets the
     * scheme: its colours only name some of libadwaita's, and the rest
     * come from whichever scheme is underneath -- so Mocha over a light
     * libadwaita is not a lighter Mocha, it is two palettes arguing.
     */
    {
        ClawtTheme theme = clawt_appearance_get_theme(appearance);

        if (theme == CLAWT_THEME_SYSTEM)
            adw_style_manager_set_color_scheme(style,
                                               ADW_COLOR_SCHEME_DEFAULT);
        else if (clawt_appearance_theme_is_dark(theme))
            adw_style_manager_set_color_scheme(style,
                                               ADW_COLOR_SCHEME_FORCE_DARK);
        else
            adw_style_manager_set_color_scheme(style,
                                               ADW_COLOR_SCHEME_FORCE_LIGHT);
    }

    clawt_gtk_apply_window_buttons(
        display, clawt_appearance_get_window_buttons(appearance));

    g_free(appearance_code_font);
    appearance_code_font =
        g_strdup(clawt_appearance_get_monospace_font(appearance));

    css = clawt_appearance_to_css(appearance);

    /*
     * The structure sheet is a constant, so it is loaded once and left
     * alone.  It used to be re-parsed on every settings change purely
     * because it was glued to the front of the generated one.
     */
    if (structure_provider == NULL) {
        structure_provider = gtk_css_provider_new();
        gtk_style_context_add_provider_for_display(
            display, GTK_STYLE_PROVIDER(structure_provider),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        {
            /* Remote view's tones come from the library's colours. */
            g_autofree gchar *view = clawt_gtk_view_css();
            g_autofree gchar *sheet = g_strconcat(CLAWT_STRUCTURE_CSS, view,
                                                  NULL);

            gtk_css_provider_load_from_string(structure_provider, sheet);
        }
    }

    /*
     * One provider, reloaded, rather than a new one each time.  Adding a
     * provider per change leaves every previous sheet on the display at
     * the same priority, so the fonts stop changing after the first edit
     * -- the oldest rule keeps winning ties.
     */
    if (appearance_provider == NULL) {
        appearance_provider = gtk_css_provider_new();
        gtk_style_context_add_provider_for_display(
            display, GTK_STYLE_PROVIDER(appearance_provider),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    }

    gtk_css_provider_load_from_string(appearance_provider, css);

    /*
     * And whatever the person running this wrote, above everything the
     * client has an opinion about.  Read once, on a worker, and again only
     * when the file changes -- see user_css_reload().
     */
    if (!user_css_started) {
        user_css_started = TRUE;
        user_css_reload();
    }
}

void
clawt_gtk_set_label_markdown(GtkLabel *label, const gchar *body)
{
    g_autofree gchar *markup =
        clawt_markdown_to_pango_full(body, appearance_code_font);
    g_autoptr(GError) error = NULL;

    if (pango_parse_markup(markup, -1, 0, NULL, NULL, NULL, &error)) {
        gtk_label_set_markup(label, markup);
        return;
    }

    g_warning("markdown produced markup Pango rejected (%s); "
              "showing it plainly", error->message);
    gtk_label_set_text(label, body != NULL ? body : "");
}

/* ── The Appearance page ─────────────────────────────────────────── */

/*
 * Saved on every change rather than behind an Apply button.
 *
 * The page is a live preview -- the font changes under the dialog as you
 * pick it -- and a preview you can see but which is not yet saved is the
 * worst of both: it looks applied, and closing the window loses it.
 */
static void
appearance_changed(ClawtWindow *self)
{
    clawt_gtk_apply_appearance(self->appearance);

    /*
     * The measure reaches a property rather than the stylesheet, so it
     * has to be pushed.  Without this the setting would be written to
     * the file, reflected in the CSS, and invisible on screen until the
     * chat page was rebuilt -- a control that appears to do nothing,
     * which is worse than one that is missing.
     *
     * Both clamps, from one resolver: a column widened while the box
     * you type into stayed put would restore exactly the misalignment
     * the composer inset exists to fix.
     */
    clawt_gtk_push_chat_measure(self);
    clawt_gtk_appearance_save_soon(self);
}

static void
on_theme_selected(GObject *row, GParamSpec *spec, gpointer user_data)
{
    ClawtWindow *self = user_data;
    guint selected = adw_combo_row_get_selected(ADW_COMBO_ROW(row));

    (void)spec;

    /*
     * An index into the library's own list rather than into a copy of
     * it. The copy here named four schemes while the web client's named
     * three, so the palette added to clawt-appearance.c reached one
     * client and not the other -- and nothing said so, because a colour
     * scheme sends no IPC frame and is no slash command.
     */
    clawt_appearance_set_scheme(
        self->appearance,
        clawt_appearance_scheme_nth_nick(
            MIN(selected, clawt_appearance_scheme_count() - 1)));
    appearance_changed(self);
}

/*
 * The column and the run gap.
 *
 * Both are 0-means-defer, like every other field on the appearance, so
 * the spin buttons run from 0 rather than from their real minimum --
 * and the library clamps anything between 0 and the floor up to it, so
 * a person dragging down from 400 lands on the minimum rather than
 * silently on "follow the shipped value".
 */
/*
 * Whether the agent list writes descriptions under the names.
 *
 * clawt_gtk_refresh_agents() rather than only saving: the sidebar is
 * built from the last `agent.list` reply and nothing about that reply
 * has changed, so without a redraw the switch would write the file, be
 * correct on the next start, and appear to do nothing now -- which this
 * page has already been fixed for once, over the measure.
 */
static void
on_show_descriptions_changed(GObject *row, GParamSpec *spec,
                             gpointer user_data)
{
    ClawtWindow *self = user_data;

    (void)spec;

    clawt_appearance_set_show_descriptions(
        self->appearance,
        adw_switch_row_get_active(ADW_SWITCH_ROW(row)));

    appearance_changed(self);
    clawt_gtk_refresh_agents(self);
}

/* Applied at once: every face on screen settles or starts blinking. */
static void
on_animate_faces_changed(GObject *row, GParamSpec *spec, gpointer user_data)
{
    ClawtWindow *self = user_data;

    (void)spec;

    clawt_appearance_set_animate_faces(
        self->appearance,
        adw_switch_row_get_active(ADW_SWITCH_ROW(row)));

    appearance_changed(self);
}

static void
on_reading_size_changed(GtkSpinButton *spin, gpointer user_data)
{
    ClawtWindow *self = user_data;
    gboolean is_gap =
        GPOINTER_TO_INT(g_object_get_data(G_OBJECT(spin), "run-gap"));
    gint value = (gint)gtk_spin_button_get_value(spin);

    if (is_gap) {
        clawt_appearance_set_run_spacing(self->appearance, value);
    } else {
        GtkWidget *combo = g_object_get_data(G_OBJECT(spin), "unit-combo");

        /*
         * The amount is meaningless without the unit beside it, so it is
         * read off the combo rather than remembered here -- 90 is nine
         * tenths of the window, ninety characters or ninety pixels, and
         * a second copy of which one it is now is a second thing to get
         * out of step.
         */
        clawt_appearance_set_measure(
            self->appearance,
            clawt_measure_unit_nth(
                adw_combo_row_get_selected(ADW_COMBO_ROW(combo))),
            value);
    }

    appearance_changed(self);
}

/*
 * Picking what the column's number means.
 *
 * The amount is re-seeded from the unit's own preset rather than
 * carried across, because the old number is in the old unit: 640 pixels
 * arriving as 240 characters is a column nobody asked for, and one that
 * has to be undone before the control is usable again.
 */
static void
on_measure_unit_selected(GObject *row, GParamSpec *spec, gpointer user_data)
{
    ClawtWindow *self = user_data;
    GtkWidget *spin = g_object_get_data(row, "amount-spin");
    ClawtMeasureUnit unit = clawt_measure_unit_nth(
        adw_combo_row_get_selected(ADW_COMBO_ROW(row)));

    (void)spec;

    if (unit == CLAWT_MEASURE_DEFAULT) {
        /*
         * Insensitive rather than hidden: a row that vanishes takes the
         * reader's place on the page with it, and coming back to find
         * the column control gone reads as the dialog having broken.
         */
        gtk_widget_set_sensitive(spin, FALSE);
        clawt_appearance_set_measure(self->appearance,
                                     CLAWT_MEASURE_DEFAULT, 0);
        appearance_changed(self);
        return;
    }

    gtk_widget_set_sensitive(spin, TRUE);

    /*
     * Blocked across the re-ranging, live for the value.
     *
     * gtk_spin_button_set_range() clamps whatever is showing into the
     * new range and emits ::value-changed doing it -- measured against
     * real GTK4, switching from 80 characters to pixels wrote `320`
     * (the pixel floor) and then `600` (the preset).  The first is an
     * intermediate nobody chose, and it reached the file and the column
     * on screen before the second overwrote it, so the transcript
     * visibly snapped to the minimum on its way.
     */
    g_signal_handlers_block_by_func(spin, on_reading_size_changed, self);
    gtk_spin_button_set_increments(GTK_SPIN_BUTTON(spin),
                                   clawt_measure_unit_step(unit),
                                   clawt_measure_unit_step(unit) * 5);
    gtk_spin_button_set_range(GTK_SPIN_BUTTON(spin),
                              clawt_measure_unit_min(unit),
                              clawt_measure_unit_max(unit));
    g_signal_handlers_unblock_by_func(spin, on_reading_size_changed, self);

    /*
     * Which fires ::value-changed and writes the pair through
     * on_reading_size_changed(), so there is one writer of the measure
     * rather than this function having its own.
     */
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin),
                              clawt_measure_unit_preset(unit));
}

static void
on_font_size_changed(GtkSpinButton *spin, gpointer user_data)
{
    ClawtWindow *self = user_data;
    gboolean monospace =
        GPOINTER_TO_INT(g_object_get_data(G_OBJECT(spin), "monospace"));
    gdouble points = gtk_spin_button_get_value(spin);

    if (monospace)
        clawt_appearance_set_monospace_size(self->appearance, points);
    else
        clawt_appearance_set_font_size(self->appearance, points);

    appearance_changed(self);
}

/*
 * The label under a font row: the chosen family, or what the desktop is
 * using when nothing is chosen.
 *
 * Naming the system font rather than saying "Default" matters, because
 * the two states look identical on screen and only one of them keeps
 * following the desktop when it changes.
 */
static void
update_font_row(ClawtWindow *self, GtkWidget *row, gboolean monospace)
{
    const gchar *chosen =
        monospace ? clawt_appearance_get_monospace_font(self->appearance)
                  : clawt_appearance_get_font(self->appearance);

    if (chosen != NULL) {
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), chosen);
        return;
    }

    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(row),
        monospace ? "Whatever the desktop uses for monospace"
                  : "Whatever the desktop uses");
}

static void
on_font_chosen(GObject *source, GAsyncResult *result, gpointer user_data)
{
    GtkWidget *row = user_data;
    ClawtWindow *self = g_object_get_data(G_OBJECT(row), "window");
    gboolean monospace =
        GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "monospace"));
    g_autoptr(PangoFontDescription) description = NULL;
    g_autoptr(GError) error = NULL;

    description = gtk_font_dialog_choose_font_finish(
        GTK_FONT_DIALOG(source), result, &error);

    /* Dismissing the chooser is not a failure worth a toast. */
    if (description == NULL)
        return;

    if (monospace)
        clawt_appearance_set_monospace_font(
            self->appearance, pango_font_description_get_family(description));
    else
        clawt_appearance_set_font(
            self->appearance, pango_font_description_get_family(description));

    /*
     * The size comes with the family from a font chooser, and ignoring
     * it would mean picking "Cantarell 14" and getting Cantarell at
     * whatever size was already set -- which reads as the size control
     * being broken.
     */
    if (pango_font_description_get_size(description) > 0) {
        gdouble points =
            (gdouble)pango_font_description_get_size(description) / PANGO_SCALE;
        GtkWidget *spin = g_object_get_data(G_OBJECT(row), "spin");

        if (monospace)
            clawt_appearance_set_monospace_size(self->appearance, points);
        else
            clawt_appearance_set_font_size(self->appearance, points);

        /*
         * Set on the widget too, so the spin button agrees with what was
         * just chosen.  ::value-changed then fires and saves, which is
         * why this happens before the explicit save below rather than
         * after it.
         */
        if (spin != NULL)
            gtk_spin_button_set_value(
                GTK_SPIN_BUTTON(spin),
                monospace
                    ? clawt_appearance_get_monospace_size(self->appearance)
                    : clawt_appearance_get_font_size(self->appearance));
    }

    update_font_row(self, row, monospace);
    appearance_changed(self);
}

static void
on_choose_font(GtkButton *button, gpointer user_data)
{
    GtkWidget *row = user_data;
    ClawtWindow *self = g_object_get_data(G_OBJECT(row), "window");
    GtkFontDialog *chooser = gtk_font_dialog_new();
    g_autoptr(PangoFontDescription) current = NULL;
    gboolean monospace =
        GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "monospace"));
    const gchar *family =
        monospace ? clawt_appearance_get_monospace_font(self->appearance)
                  : clawt_appearance_get_font(self->appearance);

    (void)button;

    gtk_font_dialog_set_title(chooser, monospace ? "Code font"
                                                 : "Interface font");

    if (family != NULL)
        current = pango_font_description_from_string(family);

    gtk_font_dialog_choose_font(chooser, GTK_WINDOW(self), current, NULL,
                                on_font_chosen, row);
    g_object_unref(chooser);
}

/*
 * Back to the desktop's own font.
 *
 * Worth its own button: clearing a font chooser is not something a font
 * chooser offers, so without this a person who tried a font could never
 * get back to following their desktop -- only to naming whatever it
 * happens to use today, which is a different and worse thing.
 */
static void
on_clear_font(GtkButton *button, gpointer user_data)
{
    GtkWidget *row = user_data;
    ClawtWindow *self = g_object_get_data(G_OBJECT(row), "window");
    gboolean monospace =
        GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "monospace"));
    GtkWidget *spin = g_object_get_data(G_OBJECT(row), "spin");

    (void)button;

    if (monospace) {
        clawt_appearance_set_monospace_font(self->appearance, NULL);
        clawt_appearance_set_monospace_size(self->appearance, 0);
    } else {
        clawt_appearance_set_font(self->appearance, NULL);
        clawt_appearance_set_font_size(self->appearance, 0);
    }

    if (spin != NULL)
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), 0);

    update_font_row(self, row, monospace);
    appearance_changed(self);
}

/*
 * One font row: a family with a chooser, and a size beside it.
 *
 * The size is a separate control from the chooser's own because 0 has to
 * be reachable, and 0 means "the desktop's size" -- which no font chooser
 * has a way to express.
 */
static GtkWidget *
build_font_group(ClawtWindow *self, const gchar *title,
                 const gchar *description, gboolean monospace)
{
    GtkWidget *group = adw_preferences_group_new();
    GtkWidget *row = adw_action_row_new();
    GtkWidget *size_row = adw_action_row_new();
    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *choose = gtk_button_new_with_label("Choose\342\200\246");
    GtkWidget *clear = gtk_button_new_from_icon_name("edit-clear-symbolic");
    /*
     * Half-point steps, one decimal shown.
     *
     * Whole points looked tidier and could not express a size people
     * actually run: Emacs states a pixel size, and 18px lands on 13.6pt
     * -- which a whole-number control silently rounds to 14, so the file
     * and the dialog disagree about what is set.
     */
    GtkWidget *spin = gtk_spin_button_new_with_range(0, 48, 0.5);

    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), title);
    adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
                                          description);

    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Font");

    g_object_set_data(G_OBJECT(row), "window", self);
    g_object_set_data(G_OBJECT(row), "monospace",
                      GINT_TO_POINTER(monospace));
    g_object_set_data(G_OBJECT(row), "spin", spin);

    gtk_widget_set_valign(buttons, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(clear, "flat");
    gtk_widget_set_tooltip_text(clear, "Follow the desktop again");

    g_signal_connect(choose, "clicked", G_CALLBACK(on_choose_font), row);
    g_signal_connect(clear, "clicked", G_CALLBACK(on_clear_font), row);

    gtk_box_append(GTK_BOX(buttons), choose);
    gtk_box_append(GTK_BOX(buttons), clear);
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), buttons);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(size_row), "Size");
    adw_action_row_set_subtitle(ADW_ACTION_ROW(size_row),
                                "0 follows the desktop");

    gtk_widget_set_valign(spin, GTK_ALIGN_CENTER);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(spin), 1);
    gtk_spin_button_set_value(
        GTK_SPIN_BUTTON(spin),
        monospace ? clawt_appearance_get_monospace_size(self->appearance)
                  : clawt_appearance_get_font_size(self->appearance));
    g_object_set_data(G_OBJECT(spin), "monospace",
                      GINT_TO_POINTER(monospace));
    g_signal_connect(spin, "value-changed",
                     G_CALLBACK(on_font_size_changed), self);

    adw_action_row_add_suffix(ADW_ACTION_ROW(size_row), spin);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), size_row);

    update_font_row(self, row, monospace);

    return group;
}

/*
 * How wide the conversation runs, and how far apart the turns sit.
 *
 * The measure was a constant in C for the whole life of the client, so
 * the single thing about reading most likely to be wrong for a given
 * person and screen was the one thing they could not change.  Whatever
 * number is chosen is right for one reader on one display.
 */
static GtkWidget *
build_reading_group(ClawtWindow *self)
{
    GtkWidget *group = adw_preferences_group_new();
    GtkWidget *unit_row = clawt_gtk_combo_row_new();
    GtkWidget *measure_row = adw_action_row_new();
    GtkWidget *gap_row = adw_action_row_new();
    GtkWidget *measure_spin = gtk_spin_button_new_with_range(1, 2, 1);
    GtkWidget *gap_spin = gtk_spin_button_new_with_range(
        0, CLAWT_APPEARANCE_MAX_RUN_SPACING, 2);
    g_autoptr(GtkStringList) unit_names = gtk_string_list_new(NULL);
    ClawtMeasureUnit unit =
        clawt_appearance_get_measure_unit(self->appearance);
    gint amount = clawt_appearance_get_measure_amount(self->appearance);
    guint selected = 0;
    guint u;

    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Reading");
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(group),
        "The conversation takes nine tenths of the window unless you say "
        "otherwise. A share follows the window; a character count follows "
        "your font; a pixel width follows neither and is exact.");

    /*
     * Built by walking the library's units rather than naming them
     * here.  A list of an option's values written into a client is how
     * a colour scheme came to be selectable in this client and not the
     * other, and `make parity` reported OK throughout because a choice
     * like this sends no IPC frame and answers no slash command.
     */
    for (u = 0; u < clawt_measure_unit_count(); u++) {
        ClawtMeasureUnit at = clawt_measure_unit_nth(u);

        gtk_string_list_append(unit_names,
                               clawt_measure_unit_label(at));

        if (at == unit)
            selected = u;
    }

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(unit_row),
                                  "Column width");
    adw_combo_row_set_model(ADW_COMBO_ROW(unit_row),
                            G_LIST_MODEL(unit_names));
    adw_combo_row_set_selected(ADW_COMBO_ROW(unit_row), selected);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), unit_row);

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(measure_row),
                                  "How much");
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(measure_row),
        "percent of the window, characters a line, or pixels");
    gtk_widget_set_valign(measure_spin, GTK_ALIGN_CENTER);

    /*
     * The range belongs to the unit, so it is set before the value and
     * again on every unit change.  A spin button built at the pixel
     * range and then handed a percentage would clamp 90 up to 320 and
     * report it back as the setting -- the shape this file already
     * records for a combo box that cannot say "something else".
     */
    if (unit == CLAWT_MEASURE_DEFAULT) {
        gtk_widget_set_sensitive(measure_spin, FALSE);
    } else {
        gtk_spin_button_set_increments(GTK_SPIN_BUTTON(measure_spin),
                                       clawt_measure_unit_step(unit),
                                       clawt_measure_unit_step(unit) * 5);
        gtk_spin_button_set_range(GTK_SPIN_BUTTON(measure_spin),
                                  clawt_measure_unit_min(unit),
                                  clawt_measure_unit_max(unit));
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(measure_spin), amount);
    }

    g_object_set_data(G_OBJECT(measure_spin), "unit-combo", unit_row);
    g_object_set_data(G_OBJECT(unit_row), "amount-spin", measure_spin);
    g_signal_connect(measure_spin, "value-changed",
                     G_CALLBACK(on_reading_size_changed), self);
    g_signal_connect(unit_row, "notify::selected",
                     G_CALLBACK(on_measure_unit_selected), self);
    adw_action_row_add_suffix(ADW_ACTION_ROW(measure_row), measure_spin);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), measure_row);

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(gap_row),
                                  "Gap between runs");
    adw_action_row_set_subtitle(ADW_ACTION_ROW(gap_row),
                                "0 follows the shipped gap");
    gtk_widget_set_valign(gap_spin, GTK_ALIGN_CENTER);
    gtk_spin_button_set_value(
        GTK_SPIN_BUTTON(gap_spin),
        clawt_appearance_get_run_spacing(self->appearance));
    g_object_set_data(G_OBJECT(gap_spin), "run-gap", GINT_TO_POINTER(TRUE));
    g_signal_connect(gap_spin, "value-changed",
                     G_CALLBACK(on_reading_size_changed), self);
    adw_action_row_add_suffix(ADW_ACTION_ROW(gap_row), gap_spin);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), gap_row);

    return group;
}

/*
 * How much of each agent the list writes down.
 *
 * Its own group rather than a row in Reading: Reading is about the
 * conversation column, and this is about the fleet beside it.
 *
 * An AdwSwitchRow, which *is* an AdwActionRow -- so the subtitle below
 * reaches the screen.  AdwEntryRow and AdwExpanderRow are not, and
 * twenty-two explanatory lines went missing across this client before
 * anybody noticed that the cast compiles either way.
 */
static GtkWidget *
build_fleet_list_group(ClawtWindow *self)
{
    GtkWidget *group = adw_preferences_group_new();
    GtkWidget *row = adw_switch_row_new();

    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group),
                                    "Agent list");
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(group),
        "A description is what tells you which agent to ask. A fleet of "
        "them is also the reason the list stops fitting on a screen.");

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  "Descriptions in the list");
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(row),
        "Off keeps them on the pointer rather than losing them");

    adw_switch_row_set_active(
        ADW_SWITCH_ROW(row),
        clawt_appearance_get_show_descriptions(self->appearance));

    /*
     * Connected after the initial state is set, or setting it would
     * fire the handler and save the file every time this page opens --
     * the same reason the colour scheme combo below is wired in this
     * order.
     */
    g_signal_connect(row, "notify::active",
                     G_CALLBACK(on_show_descriptions_changed), self);

    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);

    /*
     * Faces that move (0.53.0).  Separate from the desktop's animation
     * switch, which also stops them: somebody may want a still sidebar
     * without giving up every other animation.
     */
    {
        GtkWidget *motion = adw_switch_row_new();

        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(motion),
                                      "Animated faces");
        adw_action_row_set_subtitle(
            ADW_ACTION_ROW(motion),
            "Faces blink, and their eyes follow the pointer over an agent");
        adw_switch_row_set_active(
            ADW_SWITCH_ROW(motion),
            clawt_appearance_get_animate_faces(self->appearance));
        g_signal_connect(motion, "notify::active",
                         G_CALLBACK(on_animate_faces_changed), self);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), motion);
    }

    return group;
}

/*
 * Picking whether the window draws its buttons.  Applied at once like
 * every other row here -- the header bars change under the dialog.
 */
static void
on_window_buttons_selected(GObject *row, GParamSpec *spec,
                           gpointer user_data)
{
    ClawtWindow *self = user_data;

    (void)spec;

    clawt_appearance_set_window_buttons(
        self->appearance,
        clawt_window_buttons_nth(
            adw_combo_row_get_selected(ADW_COMBO_ROW(row))));

    appearance_changed(self);
}

/*
 * The window's own minimize, maximize and close buttons.
 *
 * The subtitle names what "automatic" found, so the row answers the
 * question it raises -- why are my buttons gone? -- without the reader
 * having to know which variables a tiling compositor sets.
 */
static GtkWidget *
build_window_group(ClawtWindow *self)
{
    GtkWidget *group = adw_preferences_group_new();
    GtkWidget *row = clawt_gtk_combo_row_new();
    g_autoptr(GtkStringList) names = gtk_string_list_new(NULL);
    g_autofree gchar *subtitle = NULL;
    const gchar *tiling = clawt_window_manager_tiling(NULL);
    ClawtWindowButtons current =
        clawt_appearance_get_window_buttons(self->appearance);
    guint selected = 0;
    guint n;

    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Window");

    for (n = 0; n < clawt_window_buttons_count(); n++) {
        gtk_string_list_append(
            names, clawt_window_buttons_label(clawt_window_buttons_nth(n)));

        if (clawt_window_buttons_nth(n) == current)
            selected = n;
    }

    subtitle = (tiling != NULL)
        ? g_strdup_printf("Minimize, maximize and close. Automatic hides "
                          "them here: this session is tiled by %s.", tiling)
        : g_strdup("Minimize, maximize and close. Automatic hides them "
                   "under a tiling window manager such as gowl or sway.");

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  "Window buttons");
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
    adw_combo_row_set_model(ADW_COMBO_ROW(row),
                            G_LIST_MODEL(g_object_ref(names)));
    adw_combo_row_set_selected(ADW_COMBO_ROW(row), selected);

    /* Connected after the initial selection, or opening the page saves. */
    g_signal_connect(row, "notify::selected",
                     G_CALLBACK(on_window_buttons_selected), self);

    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);

    return group;
}

GtkWidget *
clawt_gtk_build_appearance_page(ClawtWindow *self)
{
    GtkWidget *page = adw_preferences_page_new();
    GtkWidget *theme_group = adw_preferences_group_new();
    GtkWidget *theme_row = clawt_gtk_combo_row_new();
    g_autoptr(GtkStringList) theme_names = gtk_string_list_new(NULL);
    guint selected = 0;
    guint t;

    adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page), "Appearance");
    adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                       "applications-graphics-symbolic");

    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(theme_group),
                                    "Theme");
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(theme_group),
        "Kept on this machine rather than in clawtilla.yaml. The client "
        "can switch between daemons while it runs, and fonts that came "
        "from a daemon's config would change when you connected to "
        "another one.");

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(theme_row),
                                  "Colour scheme");
    /*
     * Built from the library's list, so a palette added there appears
     * here without this file being touched -- and cannot appear here and
     * not in the web client, which builds its own select the same way.
     */
    for (t = 0; t < clawt_appearance_scheme_count(); t++) {
        gtk_string_list_append(theme_names,
                               clawt_appearance_scheme_nth_label(t));

        if (g_strcmp0(clawt_appearance_scheme_nth_nick(t),
                      clawt_appearance_get_scheme(self->appearance)) == 0)
            selected = t;
    }

    adw_combo_row_set_model(ADW_COMBO_ROW(theme_row),
                            G_LIST_MODEL(g_object_ref(theme_names)));

    adw_combo_row_set_selected(ADW_COMBO_ROW(theme_row), selected);

    /*
     * Connected after the initial selection is set, or setting it would
     * fire the handler and save the file on every open.
     */
    g_signal_connect(theme_row, "notify::selected",
                     G_CALLBACK(on_theme_selected), self);

    adw_preferences_group_add(ADW_PREFERENCES_GROUP(theme_group), theme_row);
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(theme_group));
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(
                                 clawt_gtk_build_zoom_group(self)));

    adw_preferences_page_add(
        ADW_PREFERENCES_PAGE(page),
        ADW_PREFERENCES_GROUP(build_font_group(
            self, "Interface",
            "Everything but code: the agent list, messages, dialogs.",
            FALSE)));

    adw_preferences_page_add(
        ADW_PREFERENCES_PAGE(page),
        ADW_PREFERENCES_GROUP(build_font_group(
            self, "Code",
            "Code blocks and inline code in a conversation, and the "
            "output of the exec console.",
            TRUE)));

    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(build_reading_group(self)));

    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(build_fleet_list_group(self)));

    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(build_window_group(self)));

    /* Point and Chat's settings are this machine's too (point.yaml):
       beside the appearance, not a tab of their own -- the dialog's
       switcher has no room for another (clawt-window.c). */
    clawt_gtk_point_add_prefs(self, ADW_PREFERENCES_PAGE(page));

    return page;
}
