/*
 * clawt-appearance.c - How the client looks, on this machine
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "config/clawt-appearance.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib/gstdio.h>
#include <yaml-glib.h>

/*
 * A size nobody would type on purpose, either way round.  A file edited
 * by hand -- which this one invites, being three lines of YAML -- can
 * carry a 2 or a 2000, and a client that honoured either is a client
 * whose settings dialog has become unreadable and cannot be reopened to
 * fix itself.
 */
#define MIN_FONT_POINTS (6.0)
#define MAX_FONT_POINTS (48.0)

struct _ClawtAppearance {
    ClawtTheme theme;
    gchar     *font;
    gdouble    font_size;
    gchar     *monospace_font;
    gdouble    monospace_size;

    /*
     * CLAWT_MEASURE_DEFAULT means defer to the shipped column, like
     * every other field here.  Naming the current default instead would
     * freeze it.
     *
     * The unit is stored beside the amount rather than being implied,
     * because the two together are the setting: 90 is nine tenths of
     * the window, ninety characters or ninety pixels, and there is no
     * order of the three in which the wrong reading is harmless.
     */
    ClawtMeasureUnit measure_unit;
    gint       measure;
    gint       run_spacing;

    /*
     * Stored as the negation, so that a zeroed appearance shows
     * descriptions -- which is what every client did before this was a
     * setting, and is what the "zeroed means the shipped behaviour"
     * rule above requires.  A boolean has no third state to spend on
     * deferring, so the choice is which of the two costs nothing.
     */
    gboolean   hide_descriptions;

    /*
     * Whether the person hid the fleet sidebar.  Zero is shown, which is
     * what every client did before this was remembered.
     *
     * And how wide it is, in logical pixels.  Zero is each client's own
     * default rather than a pixel count, for the same reason: a file
     * written before the key existed must not suddenly be 180 wide.
     */
    gboolean   sidebar_collapsed;
    gint       sidebar_width;

    /*
     * Whether generated faces stay still (0.53.0): no blinking, eyes
     * that do not follow the pointer.  Stored negated for the same
     * reason as hide_descriptions -- zero is the shipped behaviour,
     * which is faces that move.
     */
    gboolean   still_faces;

    /*
     * Whether the window draws its own minimize, maximize and close
     * buttons.  Zero is "automatic": hidden under a tiling window
     * manager, shown elsewhere.
     */
    ClawtWindowButtons window_buttons;

    /*
     * How the GTK client's Office page draws the office (2D or 3D) and
     * how far its map is zoomed.  Zero is 2D at Fit, which is what the
     * page drew before either was remembered.
     */
    ClawtOfficeViewMode office_mode;
    ClawtOfficeZoom     office_zoom;
    /* where the provider usage board goes; zero is on the wall, as before */
    ClawtOfficeUsagePlacement office_usage;

    /*
     * Set only when the chosen scheme came from a file, because a
     * palette on disk has no ClawtTheme value.  The built-in schemes go
     * on `theme` as they always did, so nothing about how a choice is
     * stored or read changed.
     */
    gchar     *palette;

    /*
     * clawtilla-lrg's own settings.  Zero is the shipped value for each,
     * like every field above; the other two clients never read them.
     */
    ClawtLrgMotion     lrg_motion;
    ClawtLrgMaterial   lrg_material;
    ClawtLrgBackground lrg_background;
    gchar             *lrg_accent;
    gdouble            lrg_scale;
};

G_DEFINE_BOXED_TYPE(ClawtAppearance, clawt_appearance, clawt_appearance_copy,
                    clawt_appearance_free)

ClawtAppearance *
clawt_appearance_new(void)
{
    /*
     * Zeroed is the same thing as "defer to the system" throughout:
     * CLAWT_THEME_SYSTEM is 0, an unset family is NULL and an unset size
     * is 0.  That is on purpose -- it means a field added later defaults
     * to deferring rather than to whatever the author had in mind.
     */
    return g_new0(ClawtAppearance, 1);
}

ClawtAppearance *
clawt_appearance_copy(ClawtAppearance *self)
{
    ClawtAppearance *copy;

    g_return_val_if_fail(self != NULL, NULL);

    copy = g_new0(ClawtAppearance, 1);
    copy->theme = self->theme;
    copy->font = g_strdup(self->font);
    copy->font_size = self->font_size;
    copy->monospace_font = g_strdup(self->monospace_font);
    copy->monospace_size = self->monospace_size;
    copy->measure_unit = self->measure_unit;
    copy->measure = self->measure;
    copy->run_spacing = self->run_spacing;
    copy->hide_descriptions = self->hide_descriptions;
    copy->sidebar_collapsed = self->sidebar_collapsed;
    copy->sidebar_width = self->sidebar_width;
    copy->still_faces = self->still_faces;
    copy->window_buttons = self->window_buttons;
    copy->office_mode = self->office_mode;
    copy->office_zoom = self->office_zoom;
    copy->office_usage = self->office_usage;
    copy->palette = g_strdup(self->palette);
    copy->lrg_motion = self->lrg_motion;
    copy->lrg_material = self->lrg_material;
    copy->lrg_background = self->lrg_background;
    copy->lrg_accent = g_strdup(self->lrg_accent);
    copy->lrg_scale = self->lrg_scale;

    return copy;
}

void
clawt_appearance_free(ClawtAppearance *self)
{
    if (self == NULL)
        return;

    g_free(self->font);
    g_free(self->monospace_font);
    g_free(self->palette);
    g_free(self->lrg_accent);
    g_free(self);
}

static void
take_string_if_edited(gchar       **dest,
                      const gchar  *baseline,
                      const gchar  *edited)
{
    if (g_strcmp0(baseline, edited) == 0)
        return;

    g_free(*dest);
    *dest = g_strdup(edited);
}

void
clawt_appearance_set_from(ClawtAppearance *dest, ClawtAppearance *src)
{
    ClawtAppearance *copy;
    ClawtAppearance swapped;

    g_return_if_fail(dest != NULL);
    g_return_if_fail(src != NULL);

    /*
     * Swap the fields into a temporary and free that, so @dest's address
     * does not change and its old strings are still released.
     */
    copy = clawt_appearance_copy(src);
    swapped = *dest;
    *dest = *copy;
    *copy = swapped;
    clawt_appearance_free(copy);
}

void
clawt_appearance_merge_edits(ClawtAppearance *base,
                             ClawtAppearance *baseline,
                             ClawtAppearance *edited)
{
    g_return_if_fail(base != NULL);
    g_return_if_fail(baseline != NULL);
    g_return_if_fail(edited != NULL);

    if (edited->theme != baseline->theme)
        base->theme = edited->theme;

    take_string_if_edited(&base->font, baseline->font, edited->font);

    if (edited->font_size != baseline->font_size)
        base->font_size = edited->font_size;

    take_string_if_edited(&base->monospace_font, baseline->monospace_font,
                          edited->monospace_font);

    if (edited->monospace_size != baseline->monospace_size)
        base->monospace_size = edited->monospace_size;

    if (edited->measure_unit != baseline->measure_unit)
        base->measure_unit = edited->measure_unit;

    if (edited->measure != baseline->measure)
        base->measure = edited->measure;

    if (edited->run_spacing != baseline->run_spacing)
        base->run_spacing = edited->run_spacing;

    if (edited->hide_descriptions != baseline->hide_descriptions)
        base->hide_descriptions = edited->hide_descriptions;

    if (edited->sidebar_collapsed != baseline->sidebar_collapsed)
        base->sidebar_collapsed = edited->sidebar_collapsed;

    if (edited->sidebar_width != baseline->sidebar_width)
        base->sidebar_width = edited->sidebar_width;

    if (edited->still_faces != baseline->still_faces)
        base->still_faces = edited->still_faces;

    if (edited->window_buttons != baseline->window_buttons)
        base->window_buttons = edited->window_buttons;

    if (edited->office_mode != baseline->office_mode)
        base->office_mode = edited->office_mode;

    if (edited->office_zoom != baseline->office_zoom)
        base->office_zoom = edited->office_zoom;

    if (edited->office_usage != baseline->office_usage)
        base->office_usage = edited->office_usage;

    take_string_if_edited(&base->palette, baseline->palette, edited->palette);

    if (edited->lrg_motion != baseline->lrg_motion)
        base->lrg_motion = edited->lrg_motion;

    if (edited->lrg_material != baseline->lrg_material)
        base->lrg_material = edited->lrg_material;

    if (edited->lrg_background != baseline->lrg_background)
        base->lrg_background = edited->lrg_background;

    take_string_if_edited(&base->lrg_accent, baseline->lrg_accent,
                          edited->lrg_accent);

    if (edited->lrg_scale != baseline->lrg_scale)
        base->lrg_scale = edited->lrg_scale;
}

ClawtTheme
clawt_appearance_get_theme(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_THEME_SYSTEM);

    return self->theme;
}

void
clawt_appearance_set_theme(ClawtAppearance *self, ClawtTheme theme)
{
    g_return_if_fail(self != NULL);

    self->theme = theme;
}

const gchar *
clawt_appearance_get_font(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->font;
}

/*
 * An empty family is stored as NULL rather than "".
 *
 * They mean the same thing to a person clearing the field, and keeping
 * both would put `font: ''` in the file and a `font-family: ;` in the
 * CSS -- a rule that is not merely useless but invalid, and GTK drops the
 * whole block it appears in.
 */
static void
set_family(gchar **slot, const gchar *family)
{
    g_free(*slot);
    *slot = (family != NULL && *family != '\0') ? g_strdup(family) : NULL;

    if (*slot != NULL)
        g_strstrip(*slot);

    if (*slot != NULL && **slot == '\0')
        g_clear_pointer(slot, g_free);
}

void
clawt_appearance_set_font(ClawtAppearance *self, const gchar *family)
{
    g_return_if_fail(self != NULL);

    set_family(&self->font, family);
}

gdouble
clawt_appearance_get_font_size(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, 0.0);

    return self->font_size;
}

/*
 * Out of range is clamped rather than refused.
 *
 * This is reached from a file somebody may have edited, and from a spin
 * button; refusing would mean either a dialog that will not close or a
 * silent revert to the system size, which reads as the setting not
 * working. Zero stays zero -- that is "unset", not "very small".
 */
static gdouble
clamp_points(gdouble points)
{
    if (points <= 0.0)
        return 0.0;

    return CLAMP(points, MIN_FONT_POINTS, MAX_FONT_POINTS);
}

void
clawt_appearance_set_font_size(ClawtAppearance *self, gdouble points)
{
    g_return_if_fail(self != NULL);

    self->font_size = clamp_points(points);
}

const gchar *
clawt_appearance_get_monospace_font(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->monospace_font;
}

void
clawt_appearance_set_monospace_font(ClawtAppearance *self,
                                    const gchar *family)
{
    g_return_if_fail(self != NULL);

    set_family(&self->monospace_font, family);
}

gdouble
clawt_appearance_get_monospace_size(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, 0.0);

    return self->monospace_size;
}

void
clawt_appearance_set_monospace_size(ClawtAppearance *self, gdouble points)
{
    g_return_if_fail(self != NULL);

    self->monospace_size = clamp_points(points);
}

/* ── The measure's units ─────────────────────────────────────────── */

/*
 * One table, walked by both clients rather than copied into either.
 *
 * The colour schemes already record what the alternative costs: two
 * hand-written lists is how a palette came to be selectable in the GTK
 * combo and absent from the web select, with `make parity` reporting OK
 * throughout because a choice like this sends no IPC frame and answers
 * no slash command.
 *
 * `suffix` is what a stored measure ends in and is the whole reason the
 * value is self-describing: `90%` cannot be misread as pixels by a
 * build that has never heard of percentages, because it will not parse
 * at all and falls back to the shipped column.  A *missing* suffix is
 * pixels, handled in the parser rather than by giving pixels an empty
 * suffix here -- an empty suffix in the table would match before any
 * real one on a build whose loop happened to reach it first, so `90%`
 * would parse as 90 pixels.
 */
typedef struct {
    ClawtMeasureUnit unit;
    const gchar     *nick;
    const gchar     *label;
    const gchar     *suffix;
    gint             min;
    gint             max;
    gint             preset;
    gint             step;
} MeasureUnitInfo;

static const MeasureUnitInfo measure_units[] = {
    { CLAWT_MEASURE_DEFAULT, "default", "Follow the shipped column", "",
      0, 0, 0, 1 },
    { CLAWT_MEASURE_PERCENT, "percent", "Share of the window", "%",
      CLAWT_APPEARANCE_MIN_PERCENT, CLAWT_APPEARANCE_MAX_PERCENT,
      CLAWT_APPEARANCE_DEFAULT_PERCENT, 5 },
    { CLAWT_MEASURE_COLUMNS, "columns", "Characters a line", "ch",
      CLAWT_APPEARANCE_MIN_COLUMNS, CLAWT_APPEARANCE_MAX_COLUMNS,
      80, 5 },
    { CLAWT_MEASURE_PIXELS, "pixels", "Pixels", "px",
      CLAWT_APPEARANCE_MIN_MEASURE, CLAWT_APPEARANCE_MAX_MEASURE,
      CLAWT_CHAT_CLAMP_WIDTH, 20 }
};

static const MeasureUnitInfo *
measure_unit_info(ClawtMeasureUnit unit)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS(measure_units); i++) {
        if (measure_units[i].unit == unit)
            return &measure_units[i];
    }

    return &measure_units[0];
}

guint
clawt_measure_unit_count(void)
{
    return G_N_ELEMENTS(measure_units);
}

ClawtMeasureUnit
clawt_measure_unit_nth(guint n)
{
    if (n >= G_N_ELEMENTS(measure_units))
        return CLAWT_MEASURE_DEFAULT;

    return measure_units[n].unit;
}

const gchar *
clawt_measure_unit_nick(ClawtMeasureUnit unit)
{
    return measure_unit_info(unit)->nick;
}

const gchar *
clawt_measure_unit_label(ClawtMeasureUnit unit)
{
    return measure_unit_info(unit)->label;
}

ClawtMeasureUnit
clawt_measure_unit_from_nick(const gchar *nick)
{
    guint i;

    if (nick == NULL)
        return CLAWT_MEASURE_DEFAULT;

    for (i = 0; i < G_N_ELEMENTS(measure_units); i++) {
        if (g_ascii_strcasecmp(nick, measure_units[i].nick) == 0)
            return measure_units[i].unit;
    }

    return CLAWT_MEASURE_DEFAULT;
}

gint
clawt_measure_unit_min(ClawtMeasureUnit unit)
{
    return measure_unit_info(unit)->min;
}

gint
clawt_measure_unit_max(ClawtMeasureUnit unit)
{
    return measure_unit_info(unit)->max;
}

gint
clawt_measure_unit_preset(ClawtMeasureUnit unit)
{
    return measure_unit_info(unit)->preset;
}

gint
clawt_measure_unit_step(ClawtMeasureUnit unit)
{
    return measure_unit_info(unit)->step;
}

gboolean
clawt_measure_parse(const gchar *text, ClawtMeasureUnit *unit, gint *amount)
{
    g_autofree gchar *trimmed = NULL;
    const gchar *suffix;
    gchar *end = NULL;
    gint64 value;
    guint i;

    g_return_val_if_fail(unit != NULL, FALSE);
    g_return_val_if_fail(amount != NULL, FALSE);

    *unit = CLAWT_MEASURE_DEFAULT;
    *amount = 0;

    if (text == NULL)
        return FALSE;

    trimmed = g_strstrip(g_strdup(text));

    if (trimmed[0] == '\0')
        return FALSE;

    value = g_ascii_strtoll(trimmed, &end, 10);

    /*
     * `end` is where the digits stopped, so it is the suffix -- and it
     * is compared against the table rather than switched on, so a unit
     * added to the table is parseable without an edit here.  A suffix
     * nothing matches is the shipped column, not an error: this is a
     * preference file somebody types into, and refusing to start over a
     * typo in it would be far worse than ignoring the line.
     */
    if (end == trimmed || value <= 0)
        return FALSE;

    suffix = g_strchug(end);

    /*
     * A bare number is pixels, which is what a bare number has always
     * meant in the appearance file.  Anything else would read an
     * existing `measure: 640` as 640 of whatever the new default unit
     * was -- so a column somebody set once would silently become the
     * whole window, with nothing anywhere to say so.
     */
    if (suffix[0] == '\0') {
        *unit = CLAWT_MEASURE_PIXELS;
        *amount = (gint)CLAMP(value, (gint64)CLAWT_APPEARANCE_MIN_MEASURE,
                              (gint64)CLAWT_APPEARANCE_MAX_MEASURE);
        return TRUE;
    }

    for (i = 0; i < G_N_ELEMENTS(measure_units); i++) {
        if (measure_units[i].unit == CLAWT_MEASURE_DEFAULT)
            continue;

        if (g_ascii_strcasecmp(suffix, measure_units[i].suffix) != 0)
            continue;

        *unit = measure_units[i].unit;
        *amount = (gint)CLAMP(value, (gint64)measure_units[i].min,
                              (gint64)measure_units[i].max);
        return TRUE;
    }

    return FALSE;
}

gchar *
clawt_measure_to_string(ClawtMeasureUnit unit, gint amount)
{
    const MeasureUnitInfo *info = measure_unit_info(unit);

    if (unit == CLAWT_MEASURE_DEFAULT || amount <= 0)
        return g_strdup("");

    return g_strdup_printf("%d%s", CLAMP(amount, info->min, info->max),
                           info->suffix);
}

gchar *
clawt_measure_to_css(ClawtMeasureUnit unit, gint amount, const gchar *inset)
{
    const MeasureUnitInfo *info = measure_unit_info(unit);
    gint bounded;

    if (unit == CLAWT_MEASURE_DEFAULT || amount <= 0)
        return NULL;

    bounded = CLAMP(amount, info->min, info->max);

    /*
     * A character count is about the words, and a body starts a gutter
     * in from the column's edge -- so 80 columns without the correction
     * is 80 less the gutter's worth of characters, which is a different
     * number at every font size.  calc() is what keeps `ch` doing the
     * work it is worth having: the browser resolves it against the
     * element's own font, so changing the font size later keeps the
     * count the reader asked for.
     */
    if (unit == CLAWT_MEASURE_COLUMNS && inset != NULL)
        return g_strdup_printf("calc(%dch + %s)", bounded, inset);

    return g_strdup_printf("%d%s", bounded, info->suffix);
}

gint
clawt_measure_resolve_px(ClawtMeasureUnit unit,
                         gint             amount,
                         gint             available,
                         gdouble          char_width,
                         gint             inset)
{
    const MeasureUnitInfo *info = measure_unit_info(unit);
    gint share = CLAWT_APPEARANCE_DEFAULT_PERCENT;
    gint px;

    if (amount > 0)
        amount = CLAMP(amount, info->min, info->max);
    else
        unit = CLAWT_MEASURE_DEFAULT;

    switch (unit) {
    case CLAWT_MEASURE_PIXELS:
        px = amount;
        break;

    case CLAWT_MEASURE_COLUMNS:
        px = (gint)(amount * MAX(char_width, 1.0) + 0.5) + MAX(inset, 0);
        break;

    case CLAWT_MEASURE_PERCENT:
        share = amount;
        /* fall through */

    case CLAWT_MEASURE_DEFAULT:
    default:
        /*
         * A percentage of an unknown width is the reference column
         * rather than nothing.  A clamp is built before its widget has
         * ever been allocated, and answering 0 there would collapse the
         * transcript for the frame between construction and the first
         * size-allocate -- visible, and indistinguishable from the
         * setting being broken.
         */
        px = available > 0 ? (available * share) / 100
                           : CLAWT_CHAT_CLAMP_WIDTH;
        break;
    }

    /*
     * Floored, never capped.  A reader who asked for nine tenths of a
     * very wide display asked for exactly that, and clamping it back to
     * a typographic maximum would be a control that reports a setting
     * it did not apply -- which is the failure this file records about
     * a combo box that cannot say "something else", arrived at from the
     * other side.
     */
    if (available > 0 && px > available)
        px = available;

    if (px < CLAWT_APPEARANCE_MIN_MEASURE) {
        px = (available > 0)
             ? MIN(CLAWT_APPEARANCE_MIN_MEASURE, available)
             : CLAWT_APPEARANCE_MIN_MEASURE;
    }

    return MAX(px, 1);
}

/*
 * Out-of-range is clamped rather than refused, for the same reason a
 * font size is: this file is edited by hand, and a value that made the
 * transcript unusable would leave no obvious way to fix it from inside
 * the app.
 */
ClawtMeasureUnit
clawt_appearance_get_measure_unit(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_MEASURE_DEFAULT);

    return self->measure_unit;
}

gint
clawt_appearance_get_measure_amount(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->measure;
}

void
clawt_appearance_set_measure(ClawtAppearance *self,
                             ClawtMeasureUnit unit,
                             gint             amount)
{
    const MeasureUnitInfo *info;

    g_return_if_fail(self != NULL);

    if (amount <= 0 || unit == CLAWT_MEASURE_DEFAULT) {
        self->measure_unit = CLAWT_MEASURE_DEFAULT;
        self->measure = 0;
        return;
    }

    info = measure_unit_info(unit);
    self->measure_unit = info->unit;
    self->measure = CLAMP(amount, info->min, info->max);
}

gint
clawt_appearance_get_run_spacing(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->run_spacing;
}

void
clawt_appearance_set_run_spacing(ClawtAppearance *self, gint pixels)
{
    g_return_if_fail(self != NULL);

    if (pixels <= 0) {
        self->run_spacing = 0;
        return;
    }

    self->run_spacing = MIN(pixels, CLAWT_APPEARANCE_MAX_RUN_SPACING);
}

gboolean
clawt_appearance_get_show_descriptions(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, TRUE);

    return !self->hide_descriptions;
}

void
clawt_appearance_set_show_descriptions(ClawtAppearance *self, gboolean show)
{
    g_return_if_fail(self != NULL);

    self->hide_descriptions = !show;
}

gboolean
clawt_appearance_get_sidebar_collapsed(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return self->sidebar_collapsed;
}

void
clawt_appearance_set_sidebar_collapsed(ClawtAppearance *self,
                                       gboolean         collapsed)
{
    g_return_if_fail(self != NULL);

    self->sidebar_collapsed = collapsed ? TRUE : FALSE;
}

gint
clawt_appearance_get_sidebar_width(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->sidebar_width;
}

void
clawt_appearance_set_sidebar_width(ClawtAppearance *self, gint pixels)
{
    g_return_if_fail(self != NULL);

    /*
     * Zero is the sentinel for "the client's own default", so a negative
     * or a zero stays zero rather than becoming the minimum.  A dragged
     * width below the floor is the floor: the setter is what a hand-edited
     * file goes through, and a 2 here would make the list unreadable with
     * no obvious way back.
     */
    if (pixels <= 0) {
        self->sidebar_width = 0;
        return;
    }

    self->sidebar_width = CLAMP(pixels,
                                CLAWT_APPEARANCE_MIN_SIDEBAR_WIDTH,
                                CLAWT_APPEARANCE_MAX_SIDEBAR_WIDTH);
}

gint
clawt_appearance_fit_sidebar_width(gint stored, gint total)
{
    gint width;
    gint room;

    if (stored <= 0)
        return 0;

    width = CLAMP(stored, CLAWT_APPEARANCE_MIN_SIDEBAR_WIDTH,
                  CLAWT_APPEARANCE_MAX_SIDEBAR_WIDTH);

    if (total <= 0)
        return width;

    room = total - CLAWT_APPEARANCE_MIN_CONTENT_WIDTH;

    /*
     * A window too narrow for both floors still has to draw something.
     * The sidebar keeps its own floor; the caller is the one that decides
     * this is a drawer instead of a column.
     */
    if (room < CLAWT_APPEARANCE_MIN_SIDEBAR_WIDTH)
        return CLAWT_APPEARANCE_MIN_SIDEBAR_WIDTH;

    if (width > room)
        return room;

    return width;
}

ClawtOfficeViewMode
clawt_appearance_get_office_mode(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_OFFICE_VIEW_2D);

    return self->office_mode;
}

void
clawt_appearance_set_office_mode(ClawtAppearance *self, ClawtOfficeViewMode mode)
{
    g_return_if_fail(self != NULL);

    self->office_mode = mode == CLAWT_OFFICE_VIEW_3D ? CLAWT_OFFICE_VIEW_3D
                                                     : CLAWT_OFFICE_VIEW_2D;
}

ClawtOfficeZoom
clawt_appearance_get_office_zoom(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_OFFICE_ZOOM_FIT);

    return self->office_zoom;
}

void
clawt_appearance_set_office_zoom(ClawtAppearance *self, ClawtOfficeZoom zoom)
{
    g_return_if_fail(self != NULL);

    switch (zoom) {
    case CLAWT_OFFICE_ZOOM_1X:
    case CLAWT_OFFICE_ZOOM_2X:
    case CLAWT_OFFICE_ZOOM_PIXEL:
        self->office_zoom = zoom;
        break;
    case CLAWT_OFFICE_ZOOM_FIT:
    default:
        self->office_zoom = CLAWT_OFFICE_ZOOM_FIT;
        break;
    }
}

ClawtOfficeUsagePlacement
clawt_appearance_get_office_usage(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_OFFICE_USAGE_WORLD);

    return self->office_usage;
}

void
clawt_appearance_set_office_usage(ClawtAppearance *self, ClawtOfficeUsagePlacement usage)
{
    g_return_if_fail(self != NULL);

    self->office_usage = usage == CLAWT_OFFICE_USAGE_CORNER || usage == CLAWT_OFFICE_USAGE_OFF
                         ? usage : CLAWT_OFFICE_USAGE_WORLD;
}

gboolean
clawt_appearance_get_animate_faces(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, TRUE);

    return !self->still_faces;
}

void
clawt_appearance_set_animate_faces(ClawtAppearance *self, gboolean animate)
{
    g_return_if_fail(self != NULL);

    self->still_faces = !animate;
}

/* ── Themes ──────────────────────────────────────────────────────── */

/*
 * Catppuccin Mocha, as libadwaita's own named colours.
 *
 * Named colours rather than per-widget rules: libadwaita builds its
 * whole stylesheet out of these, so redefining them re-colours widgets
 * this client has never heard of, including the ones libadwaita adds
 * next release.  A sheet of `.headerbar { background: ... }` rules would
 * cover exactly the widgets somebody remembered.
 *
 * The full set rather than the handful that are obviously wrong without
 * it.  Every name left undefined keeps libadwaita's dark value, and its
 * dark greys are not this palette's -- the gaps show up as a card or a
 * popover that is the wrong grey next to everything around it.  The
 * foreground colours matter for the same reason in reverse: libadwaita's
 * accent_fg_color is white, which on Catppuccin blue is unreadable.
 *
 * That paragraph was written before the list under it was complete, and
 * fourteen of libadwaita 1.9's colours were missing -- which is what the
 * alerts panel found.  It is a second AdwOverlaySplitView inside the
 * first one's content, so libadwaita gives it `.sidebar-pane` *inside*
 * `.content-pane` and paints it from `--secondary-sidebar-bg-color`,
 * which this palette had never heard of.  Measured against real GTK
 * 4.22 and libadwaita 1.9.3: `#28282c`, stock GNOME's neutral grey, in
 * a window where the agent sidebar beside it was `#181825`.  The checked
 * toggle above it was worse -- `--active-toggle-bg-color` is a literal
 * `rgb(255 255 255 / 20%)` with no `@define-color` behind it at all.
 *
 * So required_colors[] below is now the list, and every palette is
 * checked against it.  A comment claiming completeness is not a check,
 * and this one was wrong for as long as it had been there.
 *
 * Four of the names are ours rather than libadwaita's: it reads
 * `--active-toggle-bg-color`, `--active-toggle-fg-color`,
 * `--overview-bg-color` and `--overview-fg-color` as custom properties
 * only, with no `@define-color` counterpart.  They are written here in
 * the palette's own dialect anyway, because append_custom_properties()
 * derives the `--token` form from it -- one list of colours, which is
 * the whole reason that function exists.  The `@define-color` those four
 * also produce is inert, and that is cheaper than a second list.
 *
 * `--banner-color` is deliberately not among them.  libadwaita sets it
 * on the `banner` element itself, so a `:root` value cannot reach it and
 * overriding it would need a rule rather than a colour.  Nothing in
 * either client draws an AdwBanner; when something does, that is a rule
 * to add, not a name missing from here.
 *
 * Palette (Mocha): base #1e1e2e, mantle #181825, crust #11111b,
 * surface0 #313244, text #cdd6f4, blue #89b4fa, lavender #b4befe,
 * green #a6e3a1, yellow #f9e2af, red #f38ba8.
 *
 * Catppuccin is MIT licensed, so the values are written here rather than
 * vendored -- ten lines of hex in the file that uses them beats a data
 * file and a loader for something that never changes at runtime.
 */
static const gchar catppuccin_mocha_css[] =
    "@define-color window_bg_color #1e1e2e;\n"
    "@define-color window_fg_color #cdd6f4;\n"
    "@define-color view_bg_color #181825;\n"
    "@define-color view_fg_color #cdd6f4;\n"
    "@define-color headerbar_bg_color #181825;\n"
    "@define-color headerbar_fg_color #cdd6f4;\n"
    "@define-color headerbar_border_color #cdd6f4;\n"
    "@define-color headerbar_backdrop_color #11111b;\n"
    "@define-color headerbar_shade_color #11111b;\n"
    "@define-color sidebar_bg_color #181825;\n"
    "@define-color sidebar_fg_color #cdd6f4;\n"
    "@define-color sidebar_backdrop_color #11111b;\n"
    "@define-color sidebar_shade_color #11111b;\n"
    "@define-color card_bg_color #313244;\n"
    "@define-color card_fg_color #cdd6f4;\n"
    "@define-color card_shade_color #11111b;\n"
    "@define-color dialog_bg_color #313244;\n"
    "@define-color dialog_fg_color #cdd6f4;\n"
    "@define-color popover_bg_color #313244;\n"
    "@define-color popover_fg_color #cdd6f4;\n"
    "@define-color accent_bg_color #89b4fa;\n"
    "@define-color accent_fg_color #11111b;\n"
    "@define-color accent_color #b4befe;\n"
    "@define-color destructive_bg_color #f38ba8;\n"
    "@define-color destructive_fg_color #11111b;\n"
    "@define-color destructive_color #f38ba8;\n"
    "@define-color error_bg_color #f38ba8;\n"
    "@define-color error_fg_color #11111b;\n"
    "@define-color error_color #f38ba8;\n"
    "@define-color success_bg_color #a6e3a1;\n"
    "@define-color success_fg_color #11111b;\n"
    "@define-color success_color #a6e3a1;\n"
    "@define-color warning_bg_color #f9e2af;\n"
    "@define-color warning_fg_color #11111b;\n"
    "@define-color warning_color #f9e2af;\n"
    "@define-color shade_color #11111b;\n"
    "@define-color scrollbar_outline_color #11111b;\n"
    "@define-color sidebar_border_color #11111b;\n"
    /*
     * A sidebar nested one level deeper, which for this client is the
     * alerts panel.  Crust, because that is the step below the mantle
     * the primary sidebar uses -- the same relationship libadwaita's own
     * dark colours have (#28282c under #2e2e32), spelled in Catppuccin.
     * Its backdrop is crust as well: there is nothing below crust to
     * darken to, and inventing one would be a colour from no palette.
     */
    "@define-color secondary_sidebar_bg_color #11111b;\n"
    "@define-color secondary_sidebar_fg_color #cdd6f4;\n"
    "@define-color secondary_sidebar_backdrop_color #11111b;\n"
    "@define-color secondary_sidebar_shade_color #11111b;\n"
    "@define-color secondary_sidebar_border_color #11111b;\n"
    "@define-color headerbar_darker_shade_color #11111b;\n"
    "@define-color popover_shade_color #11111b;\n"
    "@define-color thumbnail_bg_color #313244;\n"
    "@define-color thumbnail_fg_color #cdd6f4;\n"
    /*
     * The four libadwaita reads only as custom properties.  Surface1 for
     * the checked toggle: it has to read as raised above the trough,
     * which is what libadwaita's 20% white does over its own greys.
     */
    "@define-color active_toggle_bg_color #45475a;\n"
    "@define-color active_toggle_fg_color #cdd6f4;\n"
    "@define-color overview_bg_color #1e1e2e;\n"
    "@define-color overview_fg_color #cdd6f4;\n";

/*
 * Every colour a palette has to answer for.
 *
 * Read off libadwaita 1.9.3's own stylesheet rather than remembered:
 * `gresource extract /usr/lib64/libadwaita-1.so.0
 * /org/gnome/Adwaita/styles/gtk.css`, then every `var(--*)` in it.  That
 * is the honest source, and it is why the list is longer than the set
 * anybody would write down from the widgets they had looked at.
 *
 * Two of libadwaita's tokens are deliberately absent.  `--border-color`
 * is derived from `currentColor`, so it follows a palette's foregrounds
 * without being named.  `--banner-color` is set on the `banner` element
 * itself and cannot be reached from `:root` at all -- see the palette
 * comment above.
 *
 * The point of having it as a list is that it can be checked.  A palette
 * that omits a name does not fail: it silently keeps stock GNOME's value
 * for that one colour, which is a single widget in the wrong grey in an
 * otherwise perfect window -- exactly the report that started this, and
 * exactly the kind of thing nobody thinks to look for.  So the built-in
 * palettes are checked by tests/test-appearance.c, and a palette read
 * off disk is checked when it is read, because somebody writing their
 * own is the person most likely to leave one out and least likely to
 * know the list exists.
 *
 * A libadwaita release that grows a token is not caught by any of that.
 * Nothing hermetic can catch it -- the list lives in a library this
 * process may not even have loaded -- so it is stated here rather than
 * pretended about: when a new libadwaita lands, re-run the gresource
 * command above and diff it against this array.
 */
static const gchar *const required_colors[] = {
    "accent_bg_color",
    "accent_color",
    "accent_fg_color",
    "active_toggle_bg_color",
    "active_toggle_fg_color",
    "card_bg_color",
    "card_fg_color",
    "card_shade_color",
    "destructive_bg_color",
    "destructive_color",
    "destructive_fg_color",
    "dialog_bg_color",
    "dialog_fg_color",
    "error_bg_color",
    "error_color",
    "error_fg_color",
    "headerbar_backdrop_color",
    "headerbar_bg_color",
    "headerbar_border_color",
    "headerbar_darker_shade_color",
    "headerbar_fg_color",
    "headerbar_shade_color",
    "overview_bg_color",
    "overview_fg_color",
    "popover_bg_color",
    "popover_fg_color",
    "popover_shade_color",
    "scrollbar_outline_color",
    "secondary_sidebar_backdrop_color",
    "secondary_sidebar_bg_color",
    "secondary_sidebar_border_color",
    "secondary_sidebar_fg_color",
    "secondary_sidebar_shade_color",
    "shade_color",
    "sidebar_backdrop_color",
    "sidebar_bg_color",
    "sidebar_border_color",
    "sidebar_fg_color",
    "sidebar_shade_color",
    "success_bg_color",
    "success_color",
    "success_fg_color",
    "thumbnail_bg_color",
    "thumbnail_fg_color",
    "view_bg_color",
    "view_fg_color",
    "warning_bg_color",
    "warning_color",
    "warning_fg_color",
    "window_bg_color",
    "window_fg_color"
};

/*
 * Whether @css names @color, in either dialect.
 *
 * Both, because both are legitimate: this file writes `@define-color`
 * and lets append_custom_properties() derive the rest, while somebody
 * copying a palette off the web is as likely to have `--window-bg-color`
 * in it.  Reporting the second kind as incomplete would be a warning
 * about a file that works.
 *
 * The name must be followed by a space or a colon, so `shade_color` is
 * not found inside `card_shade_color` -- which would have made half the
 * list unfindable in the wrong direction, reporting complete palettes
 * as complete for the wrong reason.
 */
static gboolean
palette_defines(const gchar *css, const gchar *color)
{
    g_autofree gchar *at_form = NULL;
    g_autofree gchar *dashed = NULL;
    g_autofree gchar *var_form = NULL;
    const gchar *found;
    gchar *dash;

    if (css == NULL || color == NULL)
        return FALSE;

    at_form = g_strconcat("@define-color ", color, " ", NULL);

    if (strstr(css, at_form) != NULL)
        return TRUE;

    dashed = g_strdup(color);

    for (dash = dashed; *dash != '\0'; dash++) {
        if (*dash == '_')
            *dash = '-';
    }

    var_form = g_strconcat("--", dashed, ":", NULL);
    found = strstr(css, var_form);

    return found != NULL;
}

gchar **
clawt_appearance_palette_missing(const gchar *css)
{
    GPtrArray *missing = g_ptr_array_new();
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(required_colors); i++) {
        if (!palette_defines(css, required_colors[i]))
            g_ptr_array_add(missing, g_strdup(required_colors[i]));
    }

    g_ptr_array_add(missing, NULL);

    return (gchar **)g_ptr_array_free(missing, FALSE);
}

/*
 * One row per colour scheme the client offers.
 *
 * @css is %NULL for the three that are not palettes: they ask
 * libadwaita for a scheme and take its colours, which is the whole point
 * of them.  @dark is what a palette needs underneath it and is not
 * consulted for CLAWT_THEME_SYSTEM, whose answer is the desktop's.
 */
typedef struct {
    ClawtTheme   theme;
    const gchar *nick;
    const gchar *label;
    gboolean     dark;
    const gchar *css;
} ThemeInfo;

/*
 * @label is here rather than in each client because both of them offer
 * this same list, and they had a hand-written copy each: the GTK combo
 * named four schemes and the web select named three, so the palette
 * added to this file reached one client and not the other.  `make
 * parity` could not see it -- a colour scheme sends no IPC frame and is
 * no slash command -- which is the blind spot that check already has
 * recorded against it.  One list, read by both.
 */
static const ThemeInfo theme_table[] = {
    { CLAWT_THEME_SYSTEM,           "system",           "Follow the system",
      FALSE, NULL },
    { CLAWT_THEME_LIGHT,            "light",            "Light",
      FALSE, NULL },
    { CLAWT_THEME_DARK,             "dark",             "Dark",
      TRUE,  NULL },
    { CLAWT_THEME_CATPPUCCIN_MOCHA, "catppuccin-mocha", "Catppuccin Mocha",
      TRUE,  catppuccin_mocha_css }
};

/*
 * A palette found on disk.
 *
 * The nick is the file's basename without its extension, so the name a
 * person gives the file is the name they see and the name that lands in
 * their appearance file.  Nothing generates these, so nothing has to
 * agree with a table.
 */
typedef struct {
    gchar    *nick;
    gchar    *label;
    gchar    *css;
    gboolean  dark;
} Palette;

static GPtrArray *palettes;   /* Palette*, discovered once */

static void
palette_free(gpointer data)
{
    Palette *palette = data;

    g_free(palette->nick);
    g_free(palette->label);
    g_free(palette->css);
    g_free(palette);
}

/*
 * A palette may declare itself on its first line:
 *
 *   /-* clawtilla-palette: label="Gruvbox Dark" dark=1 *-/
 *
 * Both parts are optional.  Without a label the basename is used, and
 * without `dark` a palette is assumed dark -- which is the safer guess:
 * almost every hand-written palette is, and libadwaita drawing light
 * base styling under dark colours is far uglier than the reverse.
 */
static void
palette_read_header(const gchar *css, gchar **label_out, gboolean *dark_out)
{
    const gchar *at;

    *label_out = NULL;
    *dark_out = TRUE;

    if (css == NULL)
        return;

    at = strstr(css, "clawtilla-palette:");

    /* Only the header, not a mention further down the file. */
    if (at == NULL || (at - css) > 64)
        return;

    {
        const gchar *label = strstr(at, "label=\"");

        if (label != NULL) {
            const gchar *start = label + strlen("label=\"");
            const gchar *end = strchr(start, '"');

            if (end != NULL && end > start)
                *label_out = g_strndup(start, (gsize)(end - start));
        }
    }

    {
        const gchar *dark = strstr(at, "dark=");

        if (dark != NULL)
            *dark_out = (dark[strlen("dark=")] != '0');
    }
}

gchar *
clawt_appearance_palette_dir(void)
{
    return g_build_filename(g_get_user_config_dir(), "clawtilla", "palettes",
                            NULL);
}

guint
clawt_appearance_reload_palettes(void)
{
    g_autofree gchar *dir_path = clawt_appearance_palette_dir();
    g_autoptr(GDir) dir = NULL;
    const gchar *name;

    if (palettes != NULL)
        g_ptr_array_set_size(palettes, 0);
    else
        palettes = g_ptr_array_new_with_free_func(palette_free);

    dir = g_dir_open(dir_path, 0, NULL);

    /* No directory is no palettes, not an error. */
    if (dir == NULL)
        return 0;

    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *path = NULL;
        g_autofree gchar *css = NULL;
        g_autofree gchar *label = NULL;
        Palette *palette;
        gboolean dark = TRUE;

        if (!g_str_has_suffix(name, ".css"))
            continue;

        path = g_build_filename(dir_path, name, NULL);

        if (!g_file_get_contents(path, &css, NULL, NULL))
            continue;

        palette = g_new0(Palette, 1);
        palette->nick = g_strndup(name, strlen(name) - strlen(".css"));

        palette_read_header(css, &label, &dark);

        palette->label = (label != NULL) ? g_steal_pointer(&label)
                                         : g_strdup(palette->nick);
        palette->css = g_steal_pointer(&css);
        palette->dark = dark;

        /*
         * Deliberately not checked against required_colors[] here.
         *
         * The first version of this warned about every colour a palette
         * left out, which fired on the two-line example in
         * docs/clients.org -- a palette that overrides the accent and
         * the window background over libadwaita's dark scheme is a
         * documented, supported and entirely reasonable thing to write.
         * "Write the half you need; the other is inert" is the contract,
         * so a partial palette is not a mistake and saying it is trains
         * somebody to ignore the log.
         *
         * Completeness is a rule about the palettes *this repository
         * ships*, where a missing colour is drift rather than intent,
         * and tests/test-appearance.c is where that belongs.  The list
         * is public for an author who does want a complete one; the
         * whole set is in docs/clients.org.
         */
        g_ptr_array_add(palettes, palette);
    }

    return palettes->len;
}

/*
 * Discovery happens on first use, not from a call somebody has to
 * remember.
 *
 * This file already records what an uncalled factory costs: a feature
 * that is correct, tested and reached by nobody.  Every entry point
 * that can see a palette goes through here, so a client that never
 * heard of reload_palettes() still finds them.
 */
static void
ensure_palettes(void)
{
    if (palettes == NULL)
        clawt_appearance_reload_palettes();
}

static const Palette *
palette_by_nick(const gchar *nick)
{
    guint i;

    if (nick == NULL || palettes == NULL)
        return NULL;

    for (i = 0; i < palettes->len; i++) {
        const Palette *palette = g_ptr_array_index(palettes, i);

        if (g_strcmp0(palette->nick, nick) == 0)
            return palette;
    }

    return NULL;
}

static const ThemeInfo *
theme_info(ClawtTheme theme)
{
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(theme_table); i++) {
        if (theme_table[i].theme == theme)
            return &theme_table[i];
    }

    return NULL;
}

guint
clawt_appearance_theme_count(void)
{
    return (guint)G_N_ELEMENTS(theme_table);
}

ClawtTheme
clawt_appearance_theme_nth(guint n)
{
    g_return_val_if_fail(n < G_N_ELEMENTS(theme_table), CLAWT_THEME_SYSTEM);

    return theme_table[n].theme;
}

const gchar *
clawt_appearance_theme_nick(ClawtTheme theme)
{
    const ThemeInfo *info = theme_info(theme);

    return (info != NULL) ? info->nick : "system";
}

const gchar *
clawt_appearance_theme_label(ClawtTheme theme)
{
    const ThemeInfo *info = theme_info(theme);

    return (info != NULL) ? info->label : "Follow the system";
}

const gchar *
clawt_appearance_get_scheme_css(ClawtAppearance *self)
{
    const ThemeInfo *info;

    g_return_val_if_fail(self != NULL, NULL);

    if (self->palette != NULL)
        return clawt_appearance_get_palette_css(self);

    info = theme_info(self->theme);

    return (info != NULL) ? info->css : NULL;
}

const gchar *
clawt_appearance_get_palette_css(ClawtAppearance *self)
{
    const Palette *palette;

    g_return_val_if_fail(self != NULL, NULL);

    if (self->palette == NULL)
        return NULL;

    palette = palette_by_nick(self->palette);

    return (palette != NULL) ? palette->css : NULL;
}

guint
clawt_appearance_scheme_count(void)
{
    ensure_palettes();

    return (guint)G_N_ELEMENTS(theme_table) +
           (palettes != NULL ? palettes->len : 0);
}

const gchar *
clawt_appearance_scheme_nth_nick(guint n)
{
    ensure_palettes();

    if (n < G_N_ELEMENTS(theme_table))
        return theme_table[n].nick;

    n -= (guint)G_N_ELEMENTS(theme_table);

    if (palettes == NULL || n >= palettes->len)
        return "system";

    return ((const Palette *)g_ptr_array_index(palettes, n))->nick;
}

const gchar *
clawt_appearance_scheme_nth_label(guint n)
{
    ensure_palettes();

    if (n < G_N_ELEMENTS(theme_table))
        return theme_table[n].label;

    n -= (guint)G_N_ELEMENTS(theme_table);

    if (palettes == NULL || n >= palettes->len)
        return "Follow the system";

    return ((const Palette *)g_ptr_array_index(palettes, n))->label;
}

const gchar *
clawt_appearance_get_scheme(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, "system");

    if (self->palette != NULL)
        return self->palette;

    return clawt_appearance_theme_nick(self->theme);
}

void
clawt_appearance_set_scheme(ClawtAppearance *self, const gchar *nick)
{
    const Palette *palette;
    gsize i;

    g_return_if_fail(self != NULL);

    ensure_palettes();
    g_clear_pointer(&self->palette, g_free);

    for (i = 0; i < G_N_ELEMENTS(theme_table); i++) {
        if (g_strcmp0(theme_table[i].nick, nick) == 0) {
            self->theme = theme_table[i].theme;
            return;
        }
    }

    palette = palette_by_nick(nick);

    if (palette != NULL) {
        self->palette = g_strdup(palette->nick);

        /*
         * The base mode still has to be one of the built-ins, because
         * that is what libadwaita and the browser are told.  A palette
         * that says nothing is treated as dark: almost every
         * hand-written one is, and light base styling under dark
         * colours is far worse than the reverse.
         */
        self->theme = palette->dark ? CLAWT_THEME_DARK : CLAWT_THEME_LIGHT;
        return;
    }

    /*
     * An unknown nick follows the system rather than failing.
     *
     * Three ways to reach it and all of them ordinary: a palette file
     * somebody deleted, a newer build's scheme read by an older one,
     * and a hand-edited typo.  Refusing would take the fonts down with
     * the colour, which is the same forward-compatibility rule shadow
     * agents exist for.
     */
    self->theme = CLAWT_THEME_SYSTEM;
}

ClawtTheme
clawt_appearance_theme_from_nick(const gchar *nick)
{
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(theme_table); i++) {
        if (g_strcmp0(nick, theme_table[i].nick) == 0)
            return theme_table[i].theme;
    }

    return CLAWT_THEME_SYSTEM;
}

gboolean
clawt_appearance_theme_has_palette(ClawtTheme theme)
{
    const ThemeInfo *info = theme_info(theme);

    return info != NULL && info->css != NULL;
}

gboolean
clawt_appearance_theme_is_dark(ClawtTheme theme)
{
    const ThemeInfo *info = theme_info(theme);

    return info != NULL && info->dark;
}

/* ── CSS ─────────────────────────────────────────────────────────── */

/*
 * A family as CSS.
 *
 * Quoted, because a font family is arbitrary text -- "DejaVu Sans Mono"
 * has spaces and plenty have digits or punctuation.
 *
 * Then reduced to what a font name can actually contain.  A quote would
 * close the string early and hand the rest of the family to the CSS
 * parser as syntax; the braces and semicolons after it are what that
 * syntax would be made of.  Dropping all of them means the worst a
 * strange name can do is name a font nobody has, which shows up as the
 * default font rather than as a stylesheet doing something else.
 *
 * Not escaping instead: CSS string escapes are their own small language,
 * and there is nothing to preserve here.  No font on any system has a
 * brace in its name.
 */
static void
append_family(GString *out, const gchar *family)
{
    const gchar *p;

    g_string_append_c(out, '"');

    for (p = family; *p != '\0'; p++) {
        switch (*p) {
        case '"':
        case '\'':
        case '\\':
        case '{':
        case '}':
        case ';':
        case '<':
        case '>':
        case '\n':
        case '\r':
            break;
        default:
            g_string_append_c(out, *p);
            break;
        }
    }

    g_string_append_c(out, '"');
}

/*
 * The same palette again, in the dialect libadwaita's own rules read.
 *
 * `@define-color` and the `--token` custom properties are two
 * namespaces, not two spellings of one.  Measured on 1.8.7: a `.accent`
 * label under `@define-color accent_color rgb(9,9,9)` stays stock blue
 * and only moves when `:root { --accent-color: ... }` says so, while a
 * rule of our own reading `@accent_color` sees the new value and one
 * reading `var(--accent-color)` does not.  Which tokens bridge between
 * them is undocumented and has changed between releases.
 *
 * So both forms are emitted for every token, and the second is derived
 * from the first rather than written out again -- a palette is one list
 * of colours, and two hand-maintained copies of thirty-seven hex values
 * would drift the first time somebody added a colour.
 *
 * The transform is exactly libadwaita's own naming: `accent_color`
 * becomes `--accent-color`.  Anything that is not a `@define-color`
 * line is skipped rather than guessed at.
 */
static void
append_custom_properties(GString *out, const gchar *palette)
{
    g_auto(GStrv) lines = NULL;
    guint i;

    g_return_if_fail(out != NULL);

    if (palette == NULL)
        return;

    lines = g_strsplit(palette, "\n", -1);

    g_string_append(out, ":root {\n");

    for (i = 0; lines[i] != NULL; i++) {
        const gchar *rest = lines[i];
        const gchar *space;
        g_autofree gchar *name = NULL;
        g_autofree gchar *value = NULL;
        gchar *semicolon;
        gchar *dash;

        if (!g_str_has_prefix(rest, "@define-color "))
            continue;

        rest += strlen("@define-color ");
        space = strchr(rest, ' ');

        if (space == NULL)
            continue;

        name = g_strndup(rest, (gsize)(space - rest));
        value = g_strdup(space + 1);
        semicolon = strchr(value, ';');

        if (semicolon == NULL)
            continue;

        *semicolon = '\0';

        for (dash = name; *dash != '\0'; dash++) {
            if (*dash == '_')
                *dash = '-';
        }

        g_string_append_printf(out, "  --%s: %s;\n", name, value);
    }

    g_string_append(out, "}\n");
}

gchar *
clawt_appearance_to_css(ClawtAppearance *self)
{
    GString *out;

    g_return_val_if_fail(self != NULL, NULL);

    out = g_string_new(NULL);

    /*
     * The palette first, so a colour is defined before anything could
     * refer to it, and so a person reading the sheet sees what the theme
     * is before how big it is.
     *
     * Conditional, like everything else here: the three schemes that are
     * not palettes emit nothing, which is what keeps a fresh appearance
     * producing an empty stylesheet.  A sheet that named the current
     * default would freeze it.
     */
    {
        const gchar *palette = NULL;

        /*
         * A palette from disk wins over the built-in mode it is based
         * on.  Both go through append_custom_properties() for the same
         * reason: libadwaita's own rules read `--token` and not
         * `@define-color`, so a sheet emitting one form styles this
         * client's rules and leaves every libadwaita-drawn accent at
         * stock GNOME.
         */
        if (self->palette != NULL) {
            const Palette *found = palette_by_nick(self->palette);

            if (found != NULL)
                palette = found->css;
        } else if (clawt_appearance_theme_has_palette(self->theme)) {
            palette = theme_info(self->theme)->css;
        }

        if (palette != NULL) {
            g_string_append(out, palette);
            append_custom_properties(out, palette);
        }
    }

    /*
     * Nothing at all when nothing is set, rather than a sheet full of
     * `inherit`.  An empty provider still overrides nothing, but an
     * explicit rule naming the current default would freeze it -- so a
     * person who later changed their desktop font would find this app
     * alone ignoring it.
     */
    if (self->font != NULL || self->font_size > 0.0) {
        g_string_append(out, "window, popover, dialog {\n");

        if (self->font != NULL) {
            g_string_append(out, "  font-family: ");
            append_family(out, self->font);
            g_string_append(out, ";\n");
        }

        if (self->font_size > 0.0)
            g_string_append_printf(out, "  font-size: %gpt;\n",
                                   self->font_size);

        g_string_append(out, "}\n");
    }

    /*
     * The chat column, as custom properties rather than rules.
     *
     * This is step three of the configuration layer: the shipped clamp
     * and run gap used to be constants in C, so the shipped design and
     * a person's override were two different mechanisms and only one of
     * them existed.  They are tokens now, declared by whichever client
     * is rendering, and overridden here when somebody has set a value.
     *
     * Emitted as `:root` properties because the two clients apply them
     * in different vocabularies -- the web sheet reads them directly,
     * and the GTK client reads the *value* off the appearance and sets
     * its clamp, because AdwClamp takes a property and not a stylesheet.
     * The colours already work this way for the same reason.
     *
     * Still nothing at all when nothing is set.
     */
    {
        /*
         * The unit travels with the number all the way to the
         * stylesheet, so a percentage stays a percentage and a
         * character count stays `ch`.  Resolving either to pixels here
         * would be resolving it against a window this code cannot see,
         * and would freeze the answer at whatever that window happened
         * to be when the sheet was written.
         */
        g_autofree gchar *measure =
            clawt_measure_to_css(self->measure_unit, self->measure,
                                 "var(--chat-gutter)");

        if (measure != NULL || self->run_spacing > 0) {
            g_string_append(out, ":root {\n");

            if (measure != NULL)
                g_string_append_printf(out, "  --chat-measure: %s;\n",
                                       measure);

            if (self->run_spacing > 0)
                g_string_append_printf(out, "  --chat-run-gap: %dpx;\n",
                                       self->run_spacing);

            g_string_append(out, "}\n");
        }
    }

    /*
     * The console and anything tagged monospace.  GtkTextView's
     * :monospace property renders through the .monospace class, which is
     * what makes one rule cover both the exec output and any code view
     * added later.
     */
    if (self->monospace_font != NULL || self->monospace_size > 0.0) {
        g_string_append(out, ".monospace, textview.monospace {\n");

        if (self->monospace_font != NULL) {
            g_string_append(out, "  font-family: ");
            append_family(out, self->monospace_font);
            g_string_append(out, ";\n");
        }

        if (self->monospace_size > 0.0)
            g_string_append_printf(out, "  font-size: %gpt;\n",
                                   self->monospace_size);

        g_string_append(out, "}\n");
    }

    return g_string_free(out, FALSE);
}

/* ── The file ────────────────────────────────────────────────────── */

gchar *
clawt_appearance_default_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "clawtilla",
                            "appearance.yaml", NULL);
}

static const gchar *
member_string(YamlMapping *mapping, const gchar *key)
{
    YamlNode *node;

    if (mapping == NULL || key == NULL)
        return NULL;

    node = yaml_mapping_get_member(mapping, key);

    if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
        return NULL;

    return yaml_node_get_string(node);
}

ClawtAppearance *
clawt_appearance_parse(const gchar *text, GError **error)
{
    g_autoptr(YamlParser) parser = NULL;
    ClawtAppearance *self;
    YamlNode *root;
    YamlMapping *mapping;
    const gchar *value;

    g_return_val_if_fail(text != NULL, NULL);

    self = clawt_appearance_new();

    if (*text == '\0')
        return self;

    parser = yaml_parser_new();

    if (!yaml_parser_load_from_data(parser, text, -1, error)) {
        clawt_appearance_free(self);
        return NULL;
    }

    root = yaml_parser_get_root(parser);

    if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
        return self;

    mapping = yaml_node_get_mapping(root);

    clawt_appearance_set_scheme(self, member_string(mapping, "theme"));

    clawt_appearance_set_font(self, member_string(mapping, "font"));
    clawt_appearance_set_monospace_font(
        self, member_string(mapping, "monospace_font"));

    value = member_string(mapping, "font_size");

    if (value != NULL)
        clawt_appearance_set_font_size(self, g_ascii_strtod(value, NULL));

    value = member_string(mapping, "monospace_size");

    if (value != NULL)
        clawt_appearance_set_monospace_size(self,
                                            g_ascii_strtod(value, NULL));

    value = member_string(mapping, "measure");

    if (value != NULL) {
        ClawtMeasureUnit unit;
        gint amount;

        /*
         * Through the one reader, so a spelling the web client's cookie
         * accepts is a spelling this file accepts.  A value it cannot
         * place is the shipped column rather than a parse error --
         * refusing to start over a typo in a preference file would cost
         * somebody their whole client for the sake of a column width.
         */
        clawt_measure_parse(value, &unit, &amount);
        clawt_appearance_set_measure(self, unit, amount);
    }

    value = member_string(mapping, "run_spacing");

    if (value != NULL)
        clawt_appearance_set_run_spacing(
            self, (gint)g_ascii_strtoll(value, NULL, 10));

    /*
     * Absent is "show", which is what the field's zero already says --
     * so a file written before this key existed keeps the behaviour it
     * had rather than quietly losing every description.
     *
     * Anything that is not a recognisable "off" is "show" too.  A
     * preference file is edited by hand, and refusing to draw the
     * descriptions because somebody typed `agent_descriptions: yse`
     * would look exactly like the setting working.
     */
    value = member_string(mapping, "agent_descriptions");

    if (value != NULL)
        clawt_appearance_set_show_descriptions(
            self, !(g_ascii_strcasecmp(value, "false") == 0 ||
                    g_ascii_strcasecmp(value, "no") == 0 ||
                    g_strcmp0(value, "0") == 0));

    /*
     * Only a recognisable "on" hides the sidebar: a typo must not take
     * the fleet out of the window, which would look like it had gone.
     */
    /*
     * Faces move unless this is a recognisable "off", as with
     * agent_descriptions: a typo must not look like the setting working.
     */
    value = member_string(mapping, "animate_faces");

    if (value != NULL)
        clawt_appearance_set_animate_faces(
            self, !(g_ascii_strcasecmp(value, "false") == 0 ||
                    g_ascii_strcasecmp(value, "no") == 0 ||
                    g_strcmp0(value, "0") == 0));

    value = member_string(mapping, "sidebar_collapsed");

    if (value != NULL)
        clawt_appearance_set_sidebar_collapsed(
            self, g_ascii_strcasecmp(value, "true") == 0 ||
                  g_ascii_strcasecmp(value, "yes") == 0 ||
                  g_strcmp0(value, "1") == 0);

    /*
     * A width that is not a number is the default, same as an absent key.
     * A preference file is edited by hand, and refusing to start because
     * somebody typed `sidebar_width: wide` would cost them the client.
     */
    value = member_string(mapping, "sidebar_width");

    if (value != NULL) {
        gchar *end = NULL;
        gint64 n = g_ascii_strtoll(value, &end, 10);

        if (end == value)
            n = 0;
        else if (n > G_MAXINT)
            n = G_MAXINT;
        else if (n < 0)
            n = 0;

        clawt_appearance_set_sidebar_width(self, (gint)n);
    }

    /*
     * An unknown spelling is "automatic", said once on stderr, for the
     * same reason as the lrg keys below: a typo must neither cost the
     * client nor quietly pick one of the other two.
     */
    value = member_string(mapping, "window_buttons");

    if (value != NULL) {
        ClawtWindowButtons buttons = CLAWT_WINDOW_BUTTONS_AUTO;

        if (!clawt_window_buttons_from_nick(value, &buttons))
            g_warning("appearance: window_buttons '%s' is not one of "
                      "auto, show, hide; using auto", value);

        clawt_appearance_set_window_buttons(self, buttons);
    }

    /*
     * The Office page's drawing.  An unknown spelling is the shipped
     * value, said once on stderr, as for window_buttons.
     */
    value = member_string(mapping, "office_view");

    if (value != NULL) {
        ClawtOfficeViewMode mode = CLAWT_OFFICE_VIEW_2D;

        if (!clawt_office_view_mode_from_nick(value, &mode))
            g_warning("appearance: office_view '%s' is neither 2d nor 3d; "
                      "using 2d", value);

        clawt_appearance_set_office_mode(self, mode);
    }

    value = member_string(mapping, "office_zoom");

    if (value != NULL) {
        ClawtOfficeZoom zoom = CLAWT_OFFICE_ZOOM_FIT;

        if (!clawt_office_zoom_from_nick(value, &zoom))
            g_warning("appearance: office_zoom '%s' is not one of fit, pixel, "
                      "1x, 2x; using fit", value);

        clawt_appearance_set_office_zoom(self, zoom);
    }

    value = member_string(mapping, "office_usage");

    if (value != NULL) {
        ClawtOfficeUsagePlacement usage = CLAWT_OFFICE_USAGE_WORLD;

        if (!clawt_office_usage_placement_from_nick(value, &usage))
            g_warning("appearance: office_usage '%s' is not one of world, corner, "
                      "off; using world", value);

        clawt_appearance_set_office_usage(self, usage);
    }

    /*
     * clawtilla-lrg's keys.  A nick this build does not know is the
     * shipped value, said once on stderr: a hand-edited preference must
     * not cost somebody their client, and must not silently become a
     * neighbouring value either.
     */
    value = member_string(mapping, "lrg_motion");

    if (value != NULL) {
        ClawtLrgMotion motion = CLAWT_LRG_MOTION_DEFAULT;

        if (!clawt_lrg_motion_from_nick(value, &motion))
            g_warning("appearance: lrg_motion '%s' is not a motion; "
                      "using the default", value);

        clawt_appearance_set_lrg_motion(self, motion);
    }

    value = member_string(mapping, "lrg_material");

    if (value != NULL) {
        ClawtLrgMaterial material = CLAWT_LRG_MATERIAL_DEFAULT;

        if (!clawt_lrg_material_from_nick(value, &material))
            g_warning("appearance: lrg_material '%s' is not a material; "
                      "using the default", value);

        clawt_appearance_set_lrg_material(self, material);
    }

    value = member_string(mapping, "lrg_background");

    if (value != NULL) {
        ClawtLrgBackground background = CLAWT_LRG_BACKGROUND_DEFAULT;

        if (!clawt_lrg_background_from_nick(value, &background))
            g_warning("appearance: lrg_background '%s' is not a background; "
                      "using the default", value);

        clawt_appearance_set_lrg_background(self, background);
    }

    clawt_appearance_set_lrg_accent(self, member_string(mapping, "lrg_accent"));

    value = member_string(mapping, "lrg_scale");

    if (value != NULL)
        clawt_appearance_set_lrg_scale(self, g_ascii_strtod(value, NULL));

    return self;
}

/*
 * Single-quoted, whose only escape is a doubled quote -- so a family with
 * a backslash in it survives without an unescape step to get wrong.  Same
 * reasoning as the connections file.
 */
static void
append_quoted(GString *out, const gchar *key, const gchar *value)
{
    const gchar *p;

    g_string_append_printf(out, "%s: '", key);

    for (p = value; *p != '\0'; p++) {
        if (*p == '\'')
            g_string_append(out, "''");
        else
            g_string_append_c(out, *p);
    }

    g_string_append(out, "'\n");
}

gchar *
clawt_appearance_to_data(ClawtAppearance *self)
{
    GString *out;

    g_return_val_if_fail(self != NULL, NULL);

    out = g_string_new(
        "# clawtilla appearance\n"
        "#\n"
        "# How the clients look on this machine. Written by the Appearance\n"
        "# page in clawtilla-gtk's settings; edit it by hand if you prefer.\n"
        "#\n"
        "# This is deliberately not part of clawtilla.yaml. The client can\n"
        "# switch between daemons while it runs, and fonts that came from a\n"
        "# daemon's config would change when you connected to another\n"
        "# machine. Sizes are per-screen too.\n"
        "#\n"
        "# An empty font or a size of 0 means: use whatever the desktop\n"
        "# says. That is the default, and it is not the same as naming the\n"
        "# font the desktop currently uses -- a named one would stop\n"
        "# following it.\n"
        "\n");

    /*
     * The scheme's nick rather than the enum's, so a palette read from
     * a file round-trips.  Built-in schemes are unaffected -- their
     * nick is what was always written here.
     */
    append_quoted(out, "theme", clawt_appearance_get_scheme(self));

    if (self->font != NULL)
        append_quoted(out, "font", self->font);
    else
        g_string_append(out, "font: ''\n");

    g_string_append_printf(out, "font_size: %g\n", self->font_size);

    if (self->monospace_font != NULL)
        append_quoted(out, "monospace_font", self->monospace_font);
    else
        g_string_append(out, "monospace_font: ''\n");

    g_string_append_printf(out, "monospace_size: %g\n",
                           self->monospace_size);

    g_string_append(out,
        "\n"
        "# How wide the conversation column is, and how far apart one\n"
        "# person's run of messages sits from the next. Empty means use\n"
        "# the shipped value -- which is not the same as writing that\n"
        "# value here, because writing it would freeze it.\n"
        "#\n"
        "# The measure carries its own unit: '90%' is nine tenths of the\n"
        "# width the window has to give, '80ch' is eighty characters a\n"
        "# line whatever the font, and '640px' is exactly that. A bare\n"
        "# number is pixels, which is what it has always meant here.\n");

    {
        g_autofree gchar *measure =
            clawt_measure_to_string(self->measure_unit, self->measure);

        append_quoted(out, "measure", measure);
    }

    g_string_append_printf(out, "run_spacing: %d\n", self->run_spacing);

    g_string_append(out,
        "\n"
        "# Whether the agent list writes each agent's description under\n"
        "# its name. Off keeps it for the pointer -- the description is\n"
        "# still there, on the row's tooltip, which is the point: a fleet\n"
        "# of ten agents with a paragraph each does not fit on a screen.\n"
        "#\n"
        "# Unlike the sizes above this has no 'follow the shipped value':\n"
        "# a boolean has no third state, so an absent key is 'true'.\n");

    g_string_append_printf(out, "agent_descriptions: %s\n",
                           self->hide_descriptions ? "false" : "true");

    g_string_append(out,
        "\n"
        "# Whether the fleet sidebar is hidden. clawtilla-gtk and\n"
        "# clawtilla-lrg remember it when you hide or show it; the web\n"
        "# client's desktop layout has no collapse and ignores it. A narrow\n"
        "# window hides the sidebar whatever this says, and its toggle\n"
        "# then opens it over the page rather than beside it.\n");
    g_string_append_printf(out, "sidebar_collapsed: %s\n",
                           self->sidebar_collapsed ? "true" : "false");
    g_string_append(out,
        "# How wide that sidebar is, in pixels. 0 is each client's own\n"
        "# default (the GTK client's fraction, the libregnum client's 340).\n"
        "# A number is clamped to 180..640. The web client keeps its own\n"
        "# copy in the browser and does not read this.\n");
    g_string_append_printf(out, "sidebar_width: %d\n", self->sidebar_width);

    g_string_append(out,
        "\n"
        "# Whether generated faces blink and turn their eyes toward the\n"
        "# pointer while it is over an agent. false keeps them still. GTK\n"
        "# also keeps them still when the desktop turns animations off, and\n"
        "# the web client when the browser asks for reduced motion.\n");
    g_string_append_printf(out, "animate_faces: %s\n",
                           self->still_faces ? "false" : "true");

    g_string_append(out,
        "\n"
        "# The minimize, maximize and close buttons of clawtilla-gtk and\n"
        "# clawtilla-lrg. auto hides them under a tiling window manager\n"
        "# (gowl, cmacs --gowl, sway, Hyprland, niri, river, i3, ...),\n"
        "# which closes windows from the keyboard; show and hide say so\n"
        "# outright. The web client has no window of its own.\n");
    g_string_append_printf(out, "window_buttons: %s\n",
                           clawt_window_buttons_nick(self->window_buttons));

    g_string_append(out,
        "\n"
        "# How clawtilla-gtk's Office page draws the office: 2d (the map\n"
        "# from above) or 3d (the level, from an orbiting camera), and how\n"
        "# far the map is zoomed: fit, pixel, 1x or 2x. fit fills the\n"
        "# view at a fractional scale; pixel is that scale floored to a\n"
        "# whole number. The page remembers them\n"
        "# when you switch; a world with no 3D level is drawn in 2D.\n"
        "# office_usage is where provider usage is shown: world (on the\n"
        "# wall the pack tags usage_board), corner (a panel docked in the\n"
        "# view's corner) or off.\n");
    g_string_append_printf(out, "office_view: %s\n",
                           clawt_office_view_mode_nick(self->office_mode));
    g_string_append_printf(out, "office_zoom: %s\n",
                           clawt_office_zoom_nick(self->office_zoom));
    g_string_append_printf(out, "office_usage: %s\n",
                           clawt_office_usage_placement_nick(self->office_usage));

    g_string_append(out,
        "\n"
        "# clawtilla-lrg only; the GTK and web clients ignore these.\n"
        "# 'default' is the shipped value. lrg_motion: none is the\n"
        "# reduced-motion setting. An empty accent takes the palette's,\n"
        "# and an lrg_scale of 0 follows the monitor.\n");

    g_string_append_printf(out, "lrg_motion: %s\n",
                           clawt_lrg_motion_nick(self->lrg_motion));
    g_string_append_printf(out, "lrg_material: %s\n",
                           clawt_lrg_material_nick(self->lrg_material));
    g_string_append_printf(out, "lrg_background: %s\n",
                           clawt_lrg_background_nick(self->lrg_background));
    append_quoted(out, "lrg_accent",
                  (self->lrg_accent != NULL) ? self->lrg_accent : "");

    {
        gchar scale[G_ASCII_DTOSTR_BUF_SIZE];

        g_ascii_formatd(scale, sizeof(scale), "%g", self->lrg_scale);
        g_string_append_printf(out, "lrg_scale: %s\n", scale);
    }

    return g_string_free(out, FALSE);
}

ClawtAppearance *
clawt_appearance_load(const gchar *path, GError **error)
{
    g_autofree gchar *resolved = NULL;
    g_autofree gchar *text = NULL;

    resolved = path != NULL ? clawt_expand_path(path)
                            : clawt_appearance_default_path();

    if (!g_file_test(resolved, G_FILE_TEST_EXISTS))
        return clawt_appearance_new();

    if (!g_file_get_contents(resolved, &text, NULL, error)) {
        g_prefix_error(error, "%s: ", resolved);
        return NULL;
    }

    return clawt_appearance_parse(text, error);
}

gboolean
clawt_appearance_save(ClawtAppearance *self, const gchar *path,
                      GError **error)
{
    g_autofree gchar *resolved = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *text = NULL;

    g_return_val_if_fail(self != NULL, FALSE);

    resolved = path != NULL ? clawt_expand_path(path)
                            : clawt_appearance_default_path();
    dir = g_path_get_dirname(resolved);

    if (!clawt_ensure_dir(dir, 0700, error))
        return FALSE;

    text = clawt_appearance_to_data(self);

    /*
     * 0644, unlike the connections file beside it.  There is no secret
     * here, and a font choice that could not be read by a script the
     * person wrote themselves would be an odd thing to lock down.
     */
    return clawt_write_file_atomic(resolved, text, -1, 0644, FALSE, error);
}

/* ── Async load and the debounced writer ──────────────────────────── */

/*
 * Shared with every in-flight write so the writer struct can be freed
 * while a worker is still in the file. Touched from the worker only
 * through the atomics. Everything else is the main thread.
 */
typedef struct {
    gint                    ref_count;
    gint                    in_worker;
    gint                    writes;
    gboolean                hold;
    gboolean                starting;
    gchar                  *path;
    gchar                  *pending;
    ClawtAppearanceWriter *writer;
    ClawtAppearanceWriterSettled settled;
    gpointer                 settled_data;
    GDestroyNotify           settled_destroy;
} ClawtAppearanceIo;

struct _ClawtAppearanceWriter {
    guint                       delay_ms;
    guint                       save_id;
    ClawtAppearanceIo          *io;
    ClawtAppearanceWriterError  on_error;
    gpointer                    error_data;
};

typedef struct {
    gchar             *path;
    gchar             *text;
    ClawtAppearanceIo *io;
} AppearanceWrite;

static ClawtAppearanceIo *
io_new(const gchar *path)
{
    ClawtAppearanceIo *io = g_new0(ClawtAppearanceIo, 1);

    io->ref_count = 1;
    io->path = g_strdup(path);
    return io;
}

static ClawtAppearanceIo *
io_ref(ClawtAppearanceIo *io)
{
    g_atomic_int_inc(&io->ref_count);
    return io;
}

static void
io_unref(ClawtAppearanceIo *io)
{
    if (io == NULL)
        return;

    if (!g_atomic_int_dec_and_test(&io->ref_count))
        return;

    if (io->settled_destroy != NULL)
        io->settled_destroy(io->settled_data);

    g_free(io->path);
    g_free(io->pending);
    g_free(io);
}

static gchar *
resolve_appearance_path(const gchar *path)
{
    if (path != NULL)
        return clawt_expand_path(path);

    return clawt_appearance_default_path();
}

static gboolean
write_all_fd(gint fd, const gchar *text, GError **error)
{
    gsize len = strlen(text);
    gsize off = 0;

    while (off < len) {
        gssize n = write(fd, text + off, len - off);

        if (n < 0) {
            if (errno == EINTR)
                continue;

            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "writing appearance: %s", g_strerror(errno));
            return FALSE;
        }

        off += (gsize)n;
    }

    return TRUE;
}

/*
 * A FIFO has to be opened directly. clawt_write_file_atomic() writes a
 * temporary and rename()s it onto the destination, and rename() replaces
 * a FIFO with a regular file instead of blocking, which would hide a
 * stalled write from the main loop. Same shape as clients/clawt-zoom.c.
 */
static gboolean
write_appearance_bytes(const gchar *path, const gchar *text, GError **error)
{
    gboolean special;
    gint fd;

    special = g_file_test(path, G_FILE_TEST_EXISTS) &&
              !g_file_test(path, G_FILE_TEST_IS_REGULAR);

    if (special) {
        do {
            fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        } while (fd < 0 && errno == EINTR);

        if (fd < 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "opening %s: %s", path, g_strerror(errno));
            return FALSE;
        }

        if (!write_all_fd(fd, text, error)) {
            close(fd);
            return FALSE;
        }

        if (close(fd) < 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "closing %s: %s", path, g_strerror(errno));
            return FALSE;
        }

        return TRUE;
    }

    {
        g_autofree gchar *tmp = g_strdup_printf("%s.XXXXXX", path);
        gboolean ok;

        fd = g_mkstemp(tmp);

        if (fd < 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "creating %s: %s", tmp, g_strerror(errno));
            return FALSE;
        }

        ok = write_all_fd(fd, text, error);

        if (ok && fchmod(fd, 0644) < 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "setting mode on %s: %s", tmp, g_strerror(errno));
            ok = FALSE;
        }

        if (ok && close(fd) < 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "closing %s: %s", tmp, g_strerror(errno));
            ok = FALSE;
        } else if (!ok) {
            close(fd);
        }

        if (ok && g_rename(tmp, path) != 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "replacing %s: %s", path, g_strerror(errno));
            ok = FALSE;
        }

        if (!ok)
            g_unlink(tmp);

        return ok;
    }
}

static void
appearance_write_thread(GTask *task, gpointer source, gpointer task_data,
                        GCancellable *cancellable)
{
    AppearanceWrite *job = task_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;

    (void)source;
    (void)cancellable;

    /*
     * Counted at entry, before the write can block, so a stalled open
     * is already one write and not zero.
     */
    g_atomic_int_inc(&job->io->writes);
    g_atomic_int_set(&job->io->in_worker, 1);

    dir = g_path_get_dirname(job->path);

    if (!clawt_ensure_dir(dir, 0700, &error)) {
        /* error set */
    } else if (!write_appearance_bytes(job->path, job->text, &error)) {
        /* error set */
    }

    g_atomic_int_set(&job->io->in_worker, 0);

    if (error != NULL)
        g_task_return_error(task, g_steal_pointer(&error));
    else
        g_task_return_boolean(task, TRUE);
}

static void
appearance_write_free(gpointer data)
{
    AppearanceWrite *job = data;

    if (job == NULL)
        return;

    g_free(job->path);
    g_free(job->text);
    io_unref(job->io);
    g_free(job);
}

static void writer_kick(ClawtAppearanceIo *io);

static gboolean
io_busy(ClawtAppearanceIo *io)
{
    return io->pending != NULL || io->starting ||
           g_atomic_int_get(&io->in_worker) != 0;
}

/*
 * The GTK client releases its GApplication hold here. A second save
 * holds again, so this stays installed for the life of the io.
 */
static void
io_settle(ClawtAppearanceIo *io)
{
    if (io->settled == NULL || io_busy(io) || io->hold)
        return;

    io->settled(io->settled_data);
}

static void
on_write_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtAppearanceIo *io = user_data;
    g_autoptr(GError) error = NULL;
    ClawtAppearanceWriter *writer;

    (void)source;

    g_task_propagate_boolean(G_TASK(result), &error);
    io->starting = FALSE;
    writer = io->writer;

    if (writer != NULL && error != NULL && writer->on_error != NULL)
        writer->on_error(error, writer->error_data);

    writer_kick(io);
    io_settle(io);
    io_unref(io);
}

static void
writer_kick(ClawtAppearanceIo *io)
{
    AppearanceWrite *job;
    GTask *task;

    if (io->hold)
        return;

    if (io->starting || g_atomic_int_get(&io->in_worker))
        return;

    if (io->pending == NULL)
        return;

    job = g_new0(AppearanceWrite, 1);
    job->path = g_strdup(io->path);
    job->text = g_steal_pointer(&io->pending);
    job->io = io_ref(io);
    io->starting = TRUE;

    task = g_task_new(NULL, NULL, on_write_done, io_ref(io));
    g_task_set_source_tag(task, (gpointer)clawt_appearance_writer_save_soon);
    g_task_set_task_data(task, job, appearance_write_free);
    g_task_run_in_thread(task, appearance_write_thread);
    g_object_unref(task);
}

static gboolean
on_save_due(gpointer user_data)
{
    ClawtAppearanceWriter *self = user_data;

    self->save_id = 0;
    writer_kick(self->io);
    return G_SOURCE_REMOVE;
}

static void
arm_save(ClawtAppearanceWriter *self)
{
    ClawtAppearanceIo *io = self->io;

    if (self->save_id != 0) {
        g_source_remove(self->save_id);
        self->save_id = 0;
    }

    if (io->hold || io->starting || g_atomic_int_get(&io->in_worker))
        return;

    if (io->pending == NULL)
        return;

    self->save_id = g_timeout_add(self->delay_ms, on_save_due, self);
}

ClawtAppearanceWriter *
clawt_appearance_writer_new(const gchar *path)
{
    ClawtAppearanceWriter *self = g_new0(ClawtAppearanceWriter, 1);
    g_autofree gchar *resolved = resolve_appearance_path(path);

    self->delay_ms = 400;
    self->io = io_new(resolved);
    self->io->writer = self;
    return self;
}

void
clawt_appearance_writer_free(ClawtAppearanceWriter *self)
{
    ClawtAppearanceIo *io;

    if (self == NULL)
        return;

    if (self->save_id != 0) {
        g_source_remove(self->save_id);
        self->save_id = 0;
    }

    io = self->io;
    io->writer = NULL;
    self->on_error = NULL;

    /*
     * Held means the initial load has not landed. The pending text is a
     * snapshot that would replace the file, so it is dropped. A real
     * edit is merged onto the loaded settings when that read lands, and
     * that merged text is what gets written. After the load, a free
     * flushes on a worker and does not wait: the GTK client has an
     * application hold, taken when the save was queued, and releases it
     * from the completion. clawt_appearance_writer_finish() is the other
     * caller, for a loop that has already returned.
     */
    if (io->hold) {
        g_free(io->pending);
        io->pending = NULL;
    }

    writer_kick(io);
    io_settle(io);
    io_unref(io);
    g_free(self);
}

static gboolean
finish_ceiling(gpointer user_data)
{
    (void)user_data;
    return G_SOURCE_REMOVE;
}

void
clawt_appearance_writer_finish(ClawtAppearanceWriter *self, guint timeout_ms)
{
    ClawtAppearanceIo *io;
    GMainContext *context;
    gint64 end;

    if (self == NULL)
        return;

    if (self->save_id != 0) {
        g_source_remove(self->save_id);
        self->save_id = 0;
    }

    io = self->io;

    if (io->hold) {
        g_free(io->pending);
        io->pending = NULL;
    } else {
        writer_kick(io);
    }

    /*
     * The frame loop that used to dispatch this context has returned.
     * Pumping it here is that teardown, bounded, not a frame of the
     * loop. The worker writes the file; this only waits until the
     * completion has been delivered and a follow-up kick has gone idle.
     */
    context = g_main_context_get_thread_default();
    end = g_get_monotonic_time() + (gint64)timeout_ms * 1000;

    while (io_busy(io) && g_get_monotonic_time() < end) {
        gint64 left = end - g_get_monotonic_time();
        guint ms = (left > 1000) ? (guint)(left / 1000) : 1;
        GSource *ceiling = g_timeout_source_new(ms);

        g_source_set_callback(ceiling, finish_ceiling, NULL, NULL);
        g_source_attach(ceiling, context);
        g_main_context_iteration(context, TRUE);
        g_source_destroy(ceiling);
        g_source_unref(ceiling);
    }

    clawt_appearance_writer_free(self);
}

void
clawt_appearance_writer_set_delay(ClawtAppearanceWriter *self, guint delay_ms)
{
    g_return_if_fail(self != NULL);
    self->delay_ms = delay_ms;
}

void
clawt_appearance_writer_set_hold(ClawtAppearanceWriter *self, gboolean hold)
{
    g_return_if_fail(self != NULL);
    self->io->hold = hold ? TRUE : FALSE;

    if (!self->io->hold)
        arm_save(self);
}

void
clawt_appearance_writer_save_soon(ClawtAppearanceWriter *self,
                                  ClawtAppearance       *appearance)
{
    g_return_if_fail(self != NULL);
    g_return_if_fail(appearance != NULL);

    g_free(self->io->pending);
    self->io->pending = clawt_appearance_to_data(appearance);
    arm_save(self);
}

void
clawt_appearance_writer_set_error_func(ClawtAppearanceWriter      *self,
                                       ClawtAppearanceWriterError  func,
                                       gpointer                    user_data)
{
    g_return_if_fail(self != NULL);
    self->on_error = func;
    self->error_data = user_data;
}

void
clawt_appearance_writer_set_settled_func(ClawtAppearanceWriter        *self,
                                        ClawtAppearanceWriterSettled  func,
                                        gpointer                      user_data,
                                        GDestroyNotify                destroy)
{
    ClawtAppearanceIo *io;

    g_return_if_fail(self != NULL);

    io = self->io;

    if (io->settled_destroy != NULL)
        io->settled_destroy(io->settled_data);

    io->settled = func;
    io->settled_data = user_data;
    io->settled_destroy = destroy;
}

gint
clawt_appearance_writer_active(ClawtAppearanceWriter *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return g_atomic_int_get(&self->io->in_worker);
}

gint
clawt_appearance_writer_writes_started(ClawtAppearanceWriter *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return g_atomic_int_get(&self->io->writes);
}

static void
appearance_load_thread(GTask *task, gpointer source, gpointer task_data,
                       GCancellable *cancellable)
{
    const gchar *path = task_data;
    g_autofree gchar *text = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAppearance *appearance;

    (void)source;
    (void)cancellable;

    if (!g_file_test(path, G_FILE_TEST_EXISTS)) {
        g_task_return_pointer(task, clawt_appearance_new(),
                              (GDestroyNotify)clawt_appearance_free);
        return;
    }

    if (!g_file_get_contents(path, &text, NULL, &error)) {
        g_prefix_error(&error, "%s: ", path);
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    appearance = clawt_appearance_parse(text, &error);

    if (appearance == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    g_task_return_pointer(task, appearance,
                          (GDestroyNotify)clawt_appearance_free);
}

void
clawt_appearance_load_async(const gchar *path, GCancellable *cancellable,
                            GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task;
    g_autofree gchar *resolved = resolve_appearance_path(path);

    task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(task, (gpointer)clawt_appearance_load_async);
    g_task_set_task_data(task, g_steal_pointer(&resolved), g_free);
    g_task_run_in_thread(task, appearance_load_thread);
    g_object_unref(task);
}

ClawtAppearance *
clawt_appearance_load_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
    g_return_val_if_fail(g_task_get_source_tag(G_TASK(result)) ==
                             (gpointer)clawt_appearance_load_async,
                         NULL);

    return (ClawtAppearance *)g_task_propagate_pointer(G_TASK(result), error);
}

/* ── The person's own stylesheet ─────────────────────────────────── */

gchar *
clawt_appearance_user_css_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "clawtilla",
                            "style.css", NULL);
}

static void
user_css_load_thread(GTask *task, gpointer source, gpointer task_data,
                     GCancellable *cancellable)
{
    const gchar *path = task_data;
    g_autofree gchar *text = NULL;
    g_autoptr(GError) error = NULL;

    (void)source;
    (void)cancellable;

    /*
     * Read first and classify the failure after, rather than testing for
     * a regular file and then reading: one trip to a slow filesystem
     * instead of two, and no window between the test and the open.  A
     * FIFO reads like a file here, which is what lets the test stand one
     * in for a filesystem that does not answer.
     */
    if (!g_file_get_contents(path, &text, NULL, &error)) {
        if (g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT) ||
            g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOTDIR) ||
            g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_ISDIR)) {
            g_task_return_pointer(task, NULL, NULL);
            return;
        }

        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    g_task_return_pointer(task, g_steal_pointer(&text), g_free);
}

void
clawt_appearance_load_user_css_async(const gchar *path,
                                     GCancellable *cancellable,
                                     GAsyncReadyCallback callback,
                                     gpointer user_data)
{
    GTask *task;
    gchar *resolved;

    resolved = path != NULL ? g_strdup(path)
                            : clawt_appearance_user_css_path();

    task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(task,
                          (gpointer)clawt_appearance_load_user_css_async);
    g_task_set_task_data(task, resolved, g_free);
    g_task_run_in_thread(task, user_css_load_thread);
    g_object_unref(task);
}

gchar *
clawt_appearance_load_user_css_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
    g_return_val_if_fail(
        g_task_get_source_tag(G_TASK(result)) ==
            (gpointer)clawt_appearance_load_user_css_async,
        NULL);

    return (gchar *)g_task_propagate_pointer(G_TASK(result), error);
}

/* ── The libregnum client's own settings ──────────────────────────── */

typedef struct {
    gint         value;
    const gchar *nick;
    const gchar *label;
} LrgChoice;

/*
 * One table per enum, in drawing order, and every reader walks it -- the
 * nick, the label, the count and the reverse lookup cannot disagree.
 */
static const LrgChoice lrg_motion_table[] = {
    { CLAWT_LRG_MOTION_DEFAULT, "default", "Default (smooth)" },
    { CLAWT_LRG_MOTION_NONE,    "none",    "None (reduced motion)" },
    { CLAWT_LRG_MOTION_SNAPPY,  "snappy",  "Snappy" },
    { CLAWT_LRG_MOTION_SMOOTH,  "smooth",  "Smooth" },
    { CLAWT_LRG_MOTION_BOUNCY,  "bouncy",  "Bouncy" },
    { CLAWT_LRG_MOTION_WOBBLY,  "wobbly",  "Wobbly" }
};

static const LrgChoice lrg_material_table[] = {
    { CLAWT_LRG_MATERIAL_DEFAULT, "default", "Default (frosted)" },
    { CLAWT_LRG_MATERIAL_FLAT,    "flat",    "Flat" },
    { CLAWT_LRG_MATERIAL_FROSTED, "frosted", "Frosted" },
    { CLAWT_LRG_MATERIAL_GLASS,   "glass",   "Glass" }
};

static const LrgChoice lrg_background_table[] = {
    { CLAWT_LRG_BACKGROUND_DEFAULT, "default", "Default (aurora)" },
    { CLAWT_LRG_BACKGROUND_NONE,    "none",    "None" },
    { CLAWT_LRG_BACKGROUND_AURORA,  "aurora",  "Aurora" },
    { CLAWT_LRG_BACKGROUND_MESH,    "mesh",    "Mesh gradient" },
    { CLAWT_LRG_BACKGROUND_PLASMA,  "plasma",  "Plasma" }
};

static const LrgChoice *
lrg_choice_find(const LrgChoice *table, gsize n, gint value)
{
    gsize i;

    for (i = 0; i < n; i++) {
        if (table[i].value == value)
            return &table[i];
    }

    return NULL;
}

static gboolean
lrg_choice_from_nick(const LrgChoice *table, gsize n, const gchar *nick,
                     gint *out)
{
    gsize i;

    if (nick == NULL)
        return FALSE;

    for (i = 0; i < n; i++) {
        if (g_ascii_strcasecmp(table[i].nick, nick) == 0) {
            *out = table[i].value;
            return TRUE;
        }
    }

    return FALSE;
}

guint
clawt_lrg_motion_count(void)
{
    return G_N_ELEMENTS(lrg_motion_table);
}

ClawtLrgMotion
clawt_lrg_motion_nth(guint n)
{
    g_return_val_if_fail(n < G_N_ELEMENTS(lrg_motion_table),
                         CLAWT_LRG_MOTION_DEFAULT);

    return (ClawtLrgMotion)lrg_motion_table[n].value;
}

const gchar *
clawt_lrg_motion_nick(ClawtLrgMotion motion)
{
    const LrgChoice *c = lrg_choice_find(
        lrg_motion_table, G_N_ELEMENTS(lrg_motion_table), (gint)motion);

    return (c != NULL) ? c->nick : "default";
}

const gchar *
clawt_lrg_motion_label(ClawtLrgMotion motion)
{
    const LrgChoice *c = lrg_choice_find(
        lrg_motion_table, G_N_ELEMENTS(lrg_motion_table), (gint)motion);

    return (c != NULL) ? c->label : lrg_motion_table[0].label;
}

gboolean
clawt_lrg_motion_from_nick(const gchar *nick, ClawtLrgMotion *out)
{
    gint value;

    g_return_val_if_fail(out != NULL, FALSE);

    if (!lrg_choice_from_nick(lrg_motion_table,
                              G_N_ELEMENTS(lrg_motion_table), nick, &value))
        return FALSE;

    *out = (ClawtLrgMotion)value;
    return TRUE;
}

guint
clawt_lrg_material_count(void)
{
    return G_N_ELEMENTS(lrg_material_table);
}

ClawtLrgMaterial
clawt_lrg_material_nth(guint n)
{
    g_return_val_if_fail(n < G_N_ELEMENTS(lrg_material_table),
                         CLAWT_LRG_MATERIAL_DEFAULT);

    return (ClawtLrgMaterial)lrg_material_table[n].value;
}

const gchar *
clawt_lrg_material_nick(ClawtLrgMaterial material)
{
    const LrgChoice *c = lrg_choice_find(
        lrg_material_table, G_N_ELEMENTS(lrg_material_table), (gint)material);

    return (c != NULL) ? c->nick : "default";
}

const gchar *
clawt_lrg_material_label(ClawtLrgMaterial material)
{
    const LrgChoice *c = lrg_choice_find(
        lrg_material_table, G_N_ELEMENTS(lrg_material_table), (gint)material);

    return (c != NULL) ? c->label : lrg_material_table[0].label;
}

gboolean
clawt_lrg_material_from_nick(const gchar *nick, ClawtLrgMaterial *out)
{
    gint value;

    g_return_val_if_fail(out != NULL, FALSE);

    if (!lrg_choice_from_nick(lrg_material_table,
                              G_N_ELEMENTS(lrg_material_table), nick, &value))
        return FALSE;

    *out = (ClawtLrgMaterial)value;
    return TRUE;
}

guint
clawt_lrg_background_count(void)
{
    return G_N_ELEMENTS(lrg_background_table);
}

ClawtLrgBackground
clawt_lrg_background_nth(guint n)
{
    g_return_val_if_fail(n < G_N_ELEMENTS(lrg_background_table),
                         CLAWT_LRG_BACKGROUND_DEFAULT);

    return (ClawtLrgBackground)lrg_background_table[n].value;
}

const gchar *
clawt_lrg_background_nick(ClawtLrgBackground background)
{
    const LrgChoice *c = lrg_choice_find(
        lrg_background_table, G_N_ELEMENTS(lrg_background_table),
        (gint)background);

    return (c != NULL) ? c->nick : "default";
}

const gchar *
clawt_lrg_background_label(ClawtLrgBackground background)
{
    const LrgChoice *c = lrg_choice_find(
        lrg_background_table, G_N_ELEMENTS(lrg_background_table),
        (gint)background);

    return (c != NULL) ? c->label : lrg_background_table[0].label;
}

gboolean
clawt_lrg_background_from_nick(const gchar *nick, ClawtLrgBackground *out)
{
    gint value;

    g_return_val_if_fail(out != NULL, FALSE);

    if (!lrg_choice_from_nick(lrg_background_table,
                              G_N_ELEMENTS(lrg_background_table), nick,
                              &value))
        return FALSE;

    *out = (ClawtLrgBackground)value;
    return TRUE;
}

ClawtLrgMotion
clawt_appearance_get_lrg_motion(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_LRG_MOTION_DEFAULT);

    return self->lrg_motion;
}

void
clawt_appearance_set_lrg_motion(ClawtAppearance *self, ClawtLrgMotion motion)
{
    g_return_if_fail(self != NULL);

    /* a value the type does not have is the default, never a neighbour */
    if (lrg_choice_find(lrg_motion_table, G_N_ELEMENTS(lrg_motion_table),
                        (gint)motion) == NULL)
        motion = CLAWT_LRG_MOTION_DEFAULT;

    self->lrg_motion = motion;
}

ClawtLrgMaterial
clawt_appearance_get_lrg_material(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_LRG_MATERIAL_DEFAULT);

    return self->lrg_material;
}

void
clawt_appearance_set_lrg_material(ClawtAppearance *self,
                                  ClawtLrgMaterial material)
{
    g_return_if_fail(self != NULL);

    if (lrg_choice_find(lrg_material_table, G_N_ELEMENTS(lrg_material_table),
                        (gint)material) == NULL)
        material = CLAWT_LRG_MATERIAL_DEFAULT;

    self->lrg_material = material;
}

ClawtLrgBackground
clawt_appearance_get_lrg_background(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_LRG_BACKGROUND_DEFAULT);

    return self->lrg_background;
}

void
clawt_appearance_set_lrg_background(ClawtAppearance *self,
                                    ClawtLrgBackground background)
{
    g_return_if_fail(self != NULL);

    if (lrg_choice_find(lrg_background_table,
                        G_N_ELEMENTS(lrg_background_table),
                        (gint)background) == NULL)
        background = CLAWT_LRG_BACKGROUND_DEFAULT;

    self->lrg_background = background;
}

const gchar *
clawt_appearance_get_lrg_accent(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->lrg_accent;
}

/*
 * `#rgb` or `#rrggbb`, normalised to lower-case `#rrggbb`; NULL for
 * anything else.  An accent is written into the theme as a colour, so a
 * value that is not one must not survive to be misread there.
 */
static gchar *
normalise_hex_color(const gchar *text)
{
    gsize length;
    gsize i;

    if (text == NULL || text[0] != '#')
        return NULL;

    length = strlen(text + 1);

    if (length != 3 && length != 6)
        return NULL;

    for (i = 1; i <= length; i++) {
        if (!g_ascii_isxdigit(text[i]))
            return NULL;
    }

    if (length == 3) {
        gchar wide[8];

        wide[0] = '#';
        wide[1] = text[1];
        wide[2] = text[1];
        wide[3] = text[2];
        wide[4] = text[2];
        wide[5] = text[3];
        wide[6] = text[3];
        wide[7] = '\0';

        return g_ascii_strdown(wide, -1);
    }

    return g_ascii_strdown(text, -1);
}

void
clawt_appearance_set_lrg_accent(ClawtAppearance *self, const gchar *accent)
{
    g_return_if_fail(self != NULL);

    g_free(self->lrg_accent);
    self->lrg_accent = normalise_hex_color(accent);
}

gdouble
clawt_appearance_get_lrg_scale(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, 0.0);

    return self->lrg_scale;
}

void
clawt_appearance_set_lrg_scale(ClawtAppearance *self, gdouble scale)
{
    g_return_if_fail(self != NULL);

    if (!(scale > 0.0)) {
        self->lrg_scale = 0.0;
        return;
    }

    self->lrg_scale = CLAMP(scale, CLAWT_LRG_SCALE_MIN, CLAWT_LRG_SCALE_MAX);
}

/* ── Reading a palette colour by colour ───────────────────────────── */

#define PALETTE_MAX_DEPTH (8)

static gboolean palette_resolve(const gchar *css, const gchar *expr,
                                gdouble rgba[4], guint depth);

static gboolean
parse_hex(const gchar *hex, gdouble rgba[4])
{
    gsize length = strlen(hex);
    guint values[8];
    gsize i;

    if (length != 3 && length != 4 && length != 6 && length != 8)
        return FALSE;

    for (i = 0; i < length; i++) {
        if (!g_ascii_isxdigit(hex[i]))
            return FALSE;

        values[i] = (guint)g_ascii_xdigit_value(hex[i]);
    }

    if (length <= 4) {
        rgba[0] = (gdouble)(values[0] * 17) / 255.0;
        rgba[1] = (gdouble)(values[1] * 17) / 255.0;
        rgba[2] = (gdouble)(values[2] * 17) / 255.0;
        rgba[3] = (length == 4) ? (gdouble)(values[3] * 17) / 255.0 : 1.0;
    } else {
        rgba[0] = (gdouble)(values[0] * 16 + values[1]) / 255.0;
        rgba[1] = (gdouble)(values[2] * 16 + values[3]) / 255.0;
        rgba[2] = (gdouble)(values[4] * 16 + values[5]) / 255.0;
        rgba[3] = (length == 8) ? (gdouble)(values[6] * 16 + values[7]) / 255.0
                                : 1.0;
    }

    return TRUE;
}

/* A number, with `%` meaning a fraction of @scale. */
static gboolean
parse_component(const gchar *text, gdouble scale, gdouble *out)
{
    gchar *end = NULL;
    gdouble value;

    text = g_strstrip((gchar *)text);
    value = g_ascii_strtod(text, &end);

    if (end == text)
        return FALSE;

    while (*end == ' ')
        end++;

    if (*end == '%')
        value = value / 100.0 * scale;
    else if (*end != '\0')
        return FALSE;

    *out = value;
    return TRUE;
}

/* `rgb(r, g, b)`, `rgba(r, g, b, a)`, `rgb(r g b / a)` */
static gboolean
parse_rgb_function(const gchar *args, gdouble rgba[4])
{
    g_autofree gchar *copy = g_strdup(args);
    g_auto(GStrv) parts = NULL;
    gchar *slash;
    gdouble values[4] = { 0.0, 0.0, 0.0, 1.0 };
    guint n;
    guint i;

    slash = strchr(copy, '/');

    if (slash != NULL)
        *slash = ',';

    g_strdelimit(copy, " \t", ',');
    parts = g_strsplit(copy, ",", -1);

    for (i = 0, n = 0; parts[i] != NULL; i++) {
        if (*g_strstrip(parts[i]) == '\0')
            continue;

        if (n >= 4)
            return FALSE;

        if (!parse_component(parts[i], (n == 3) ? 1.0 : 255.0, &values[n]))
            return FALSE;

        n++;
    }

    if (n != 3 && n != 4)
        return FALSE;

    rgba[0] = CLAMP(values[0] / 255.0, 0.0, 1.0);
    rgba[1] = CLAMP(values[1] / 255.0, 0.0, 1.0);
    rgba[2] = CLAMP(values[2] / 255.0, 0.0, 1.0);
    rgba[3] = CLAMP(values[3], 0.0, 1.0);

    return TRUE;
}

/* The expression after `@define-color <name>`, or NULL. */
static gchar *
palette_lookup(const gchar *css, const gchar *name)
{
    const gchar *p = css;
    gsize name_length = strlen(name);

    while ((p = strstr(p, "@define-color")) != NULL) {
        const gchar *q = p + strlen("@define-color");
        const gchar *end;

        while (*q == ' ' || *q == '\t')
            q++;

        if (strncmp(q, name, name_length) == 0 &&
            (q[name_length] == ' ' || q[name_length] == '\t')) {
            q += name_length;
            end = strchr(q, ';');

            if (end == NULL)
                return NULL;

            return g_strstrip(g_strndup(q, (gsize)(end - q)));
        }

        p = q;
    }

    return NULL;
}

static gboolean
palette_resolve(const gchar *css, const gchar *expr, gdouble rgba[4],
                guint depth)
{
    gsize length;

    if (depth > PALETTE_MAX_DEPTH || expr == NULL)
        return FALSE;

    length = strlen(expr);

    if (expr[0] == '#')
        return parse_hex(expr + 1, rgba);

    if (expr[0] == '@') {
        g_autofree gchar *target = palette_lookup(css, expr + 1);

        return palette_resolve(css, target, rgba, depth + 1);
    }

    if (length > 0 && expr[length - 1] == ')') {
        const gchar *open = strchr(expr, '(');
        g_autofree gchar *function = NULL;
        g_autofree gchar *args = NULL;

        if (open == NULL)
            return FALSE;

        function = g_strstrip(g_strndup(expr, (gsize)(open - expr)));
        args = g_strndup(open + 1, length - (gsize)(open - expr) - 2);

        if (g_strcmp0(function, "rgb") == 0 ||
            g_strcmp0(function, "rgba") == 0)
            return parse_rgb_function(args, rgba);

        if (g_strcmp0(function, "alpha") == 0) {
            gchar *comma = strrchr(args, ',');
            gdouble factor;

            if (comma == NULL)
                return FALSE;

            *comma = '\0';

            if (!parse_component(comma + 1, 1.0, &factor))
                return FALSE;

            if (!palette_resolve(css, g_strstrip(args), rgba, depth + 1))
                return FALSE;

            rgba[3] = CLAMP(rgba[3] * factor, 0.0, 1.0);
            return TRUE;
        }
    }

    return FALSE;
}

gboolean
clawt_palette_color(const gchar *css, const gchar *name, gdouble rgba[4])
{
    g_autofree gchar *expr = NULL;
    gdouble out[4];

    g_return_val_if_fail(name != NULL, FALSE);
    g_return_val_if_fail(rgba != NULL, FALSE);

    if (css == NULL)
        return FALSE;

    expr = palette_lookup(css, name);

    if (!palette_resolve(css, expr, out, 0))
        return FALSE;

    memcpy(rgba, out, sizeof(out));
    return TRUE;
}

/* ── Window buttons ───────────────────────────────────────────────── */

static const LrgChoice window_buttons_table[] = {
    { CLAWT_WINDOW_BUTTONS_AUTO, "auto", "Automatic (hidden when tiling)" },
    { CLAWT_WINDOW_BUTTONS_SHOW, "show", "Always" },
    { CLAWT_WINDOW_BUTTONS_HIDE, "hide", "Never" }
};

guint
clawt_window_buttons_count(void)
{
    return G_N_ELEMENTS(window_buttons_table);
}

ClawtWindowButtons
clawt_window_buttons_nth(guint n)
{
    g_return_val_if_fail(n < G_N_ELEMENTS(window_buttons_table),
                         CLAWT_WINDOW_BUTTONS_AUTO);

    return (ClawtWindowButtons)window_buttons_table[n].value;
}

const gchar *
clawt_window_buttons_nick(ClawtWindowButtons buttons)
{
    const LrgChoice *c = lrg_choice_find(
        window_buttons_table, G_N_ELEMENTS(window_buttons_table),
        (gint)buttons);

    return (c != NULL) ? c->nick : "auto";
}

const gchar *
clawt_window_buttons_label(ClawtWindowButtons buttons)
{
    const LrgChoice *c = lrg_choice_find(
        window_buttons_table, G_N_ELEMENTS(window_buttons_table),
        (gint)buttons);

    return (c != NULL) ? c->label : window_buttons_table[0].label;
}

gboolean
clawt_window_buttons_from_nick(const gchar *nick, ClawtWindowButtons *out)
{
    gint value;

    g_return_val_if_fail(out != NULL, FALSE);

    if (!lrg_choice_from_nick(window_buttons_table,
                              G_N_ELEMENTS(window_buttons_table), nick,
                              &value))
        return FALSE;

    *out = (ClawtWindowButtons)value;
    return TRUE;
}

ClawtWindowButtons
clawt_appearance_get_window_buttons(ClawtAppearance *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_WINDOW_BUTTONS_AUTO);

    return self->window_buttons;
}

void
clawt_appearance_set_window_buttons(ClawtAppearance   *self,
                                    ClawtWindowButtons buttons)
{
    g_return_if_fail(self != NULL);

    if (lrg_choice_find(window_buttons_table,
                        G_N_ELEMENTS(window_buttons_table),
                        (gint)buttons) == NULL)
        buttons = CLAWT_WINDOW_BUTTONS_AUTO;

    self->window_buttons = buttons;
}

/*
 * The variables a tiling compositor sets for the processes it starts,
 * and the name each one stands for.  Read before the desktop names: see
 * clawt_window_manager_tiling() for why a nested session needs that.
 */
static const struct {
    const gchar *variable;
    const gchar *name;
} tiling_sockets[] = {
    { "GOWL_SOCKET",                  "gowl" },
    { "SWAYSOCK",                     "sway" },
    { "HYPRLAND_INSTANCE_SIGNATURE",  "Hyprland" },
    { "NIRI_SOCKET",                  "niri" },
    { "I3SOCK",                       "i3" }
};

/*
 * Desktop names that are tiling window managers, as they appear in
 * XDG_CURRENT_DESKTOP, XDG_SESSION_DESKTOP or DESKTOP_SESSION.  Compared
 * case-insensitively, so "Hyprland" and "hyprland" are one entry.
 *
 * Names are read in the order the session lists them, which is what
 * makes gowl's own session work: its desktop entry declares
 * "gowl:wlroots:GNOME", GNOME last for software that only knows a fixed
 * set of desktops, and gowl is found before GNOME is looked at.
 *
 * Only managers that tile by default.  GNOME, KDE and COSMIC can tile
 * but float unless asked, and a window there that lost its close button
 * would have no other way to close with the mouse.
 */
static const gchar * const tiling_names[] = {
    "gowl", "sway", "swayfx", "hyprland", "niri", "river", "dwl", "mango",
    "miracle-wm", "i3", "dwm", "qtile", "bspwm", "awesome", "xmonad",
    "herbstluftwm", "leftwm", "spectrwm", "ratpoison", "stumpwm", "exwm",
    "notion", "wmii", "instantwm", "cagebreak"
};

/*
 * One variable out of @envp, or out of this process's environment when
 * @envp is NULL.  An empty value counts as unset: an exported but blank
 * SWAYSOCK says nothing about the session.
 */
static const gchar *
tiling_getenv(const gchar * const *envp, const gchar *variable)
{
    const gchar *value;

    value = (envp != NULL)
        ? g_environ_getenv((gchar **)envp, variable)
        : g_getenv(variable);

    return (value != NULL && *value != '\0') ? value : NULL;
}

/*
 * The entry of tiling_names[] that @value names, or NULL.  @value may be
 * a colon-separated list, as XDG_CURRENT_DESKTOP is ("sway:wlroots").
 */
static const gchar *
tiling_name_in(const gchar *value)
{
    g_auto(GStrv) parts = NULL;
    guint i;
    gsize n;

    if (value == NULL)
        return NULL;

    parts = g_strsplit(value, ":", -1);

    for (i = 0; parts[i] != NULL; i++) {
        g_strstrip(parts[i]);

        for (n = 0; n < G_N_ELEMENTS(tiling_names); n++) {
            if (g_ascii_strcasecmp(parts[i], tiling_names[n]) == 0)
                return tiling_names[n];
        }
    }

    return NULL;
}

const gchar *
clawt_window_manager_tiling(const gchar * const *envp)
{
    static const gchar * const desktop_variables[] = {
        "XDG_CURRENT_DESKTOP", "XDG_SESSION_DESKTOP", "DESKTOP_SESSION"
    };
    gsize i;

    /* The compositor's own socket: set by it alone, inherited by all. */
    for (i = 0; i < G_N_ELEMENTS(tiling_sockets); i++) {
        if (tiling_getenv(envp, tiling_sockets[i].variable) != NULL)
            return tiling_sockets[i].name;
    }

    /* Then what the session calls itself. */
    for (i = 0; i < G_N_ELEMENTS(desktop_variables); i++) {
        const gchar *name = tiling_name_in(
            tiling_getenv(envp, desktop_variables[i]));

        if (name != NULL)
            return name;
    }

    return NULL;
}

gboolean
clawt_window_buttons_shown(ClawtWindowButtons buttons,
                           const gchar * const *envp)
{
    switch (buttons) {
    case CLAWT_WINDOW_BUTTONS_SHOW:
        return TRUE;
    case CLAWT_WINDOW_BUTTONS_HIDE:
        return FALSE;
    case CLAWT_WINDOW_BUTTONS_AUTO:
    default:
        return clawt_window_manager_tiling(envp) == NULL;
    }
}
