/*
 * clawt-appearance.h - How the client looks, on this machine
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * These live in the *client's* config rather than in clawtilla.yaml, for
 * the same reason connection profiles do -- and the reason is sharper
 * here, because the client can switch daemons while it is running.  Fonts
 * that came from the daemon's config would change when you connected to
 * a workstation and change back when you went home, which is nobody's
 * idea of a preference.
 *
 * They are also per-machine by nature: the size that is right on a
 * laptop is not the size that is right on a 4K panel, and the same
 * clawtilla.yaml is often the same fleet seen from both.
 *
 * Every value has an "unset" that means *defer to the system* rather
 * than a hardcoded fallback -- an empty font name, a zero size,
 * CLAWT_THEME_SYSTEM.  A client that shipped its own idea of a font
 * would override the one the person chose for their desktop, on a
 * machine where they had never opened this dialog.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-types.h"
#include "office/clawt-office-view.h"

G_BEGIN_DECLS

/**
 * ClawtTheme:
 * @CLAWT_THEME_SYSTEM: follow the desktop's light/dark preference
 * @CLAWT_THEME_LIGHT: always light
 * @CLAWT_THEME_DARK: always dark
 * @CLAWT_THEME_CATPPUCCIN_MOCHA: the Catppuccin Mocha palette, dark
 *
 * Which colour scheme the client asks libadwaita for.
 *
 * A named palette is one more answer to that same question rather than a
 * second setting beside it.  The alternative -- a `palette` string next
 * to the enum -- immediately raises what `theme: light` plus
 * `palette: mocha` is supposed to mean, and there is no good answer:
 * every palette is drawn for one scheme and is wrong over the other.
 * Keeping one axis means that state cannot be written down.
 *
 * The enum does not grow a case per palette anywhere it is used: the
 * colours live in a table in clawt-appearance.c and everything else asks
 * clawt_appearance_theme_has_palette() and
 * clawt_appearance_theme_is_dark().  Another palette is one enum value
 * and one row.
 */
typedef enum {
    CLAWT_THEME_SYSTEM = 0,
    CLAWT_THEME_LIGHT,
    CLAWT_THEME_DARK,
    CLAWT_THEME_CATPPUCCIN_MOCHA
} ClawtTheme;

#define CLAWT_TYPE_APPEARANCE (clawt_appearance_get_type())

typedef struct _ClawtAppearance ClawtAppearance;

GType clawt_appearance_get_type(void) G_GNUC_CONST;

/**
 * clawt_appearance_new:
 *
 * Appearance that defers to the system in every respect.
 *
 * Returns: (transfer full): a new #ClawtAppearance
 */
ClawtAppearance *clawt_appearance_new(void);

ClawtAppearance *clawt_appearance_copy(ClawtAppearance *self);
void             clawt_appearance_free(ClawtAppearance *self);

ClawtTheme   clawt_appearance_get_theme(ClawtAppearance *self);
void         clawt_appearance_set_theme(ClawtAppearance *self,
                                        ClawtTheme       theme);

/**
 * clawt_appearance_theme_has_palette:
 * @theme: a #ClawtTheme
 *
 * Whether @theme brings colours of its own, as opposed to only asking
 * libadwaita for a light or dark scheme.
 *
 * Returns: %TRUE for a named palette
 */
/**
 * clawt_appearance_theme_count:
 *
 * How many colour schemes the library offers.
 *
 * A client builds its own control from this rather than from a list of
 * its own.  Two copies is how the GTK combo came to name four schemes
 * while the web select named three, with nothing to say so: a colour
 * scheme sends no IPC frame and is no slash command, so `make parity`
 * looks straight past it.
 *
 * Returns: the number of schemes
 */
guint        clawt_appearance_theme_count(void);

/**
 * clawt_appearance_theme_nth:
 * @n: an index below clawt_appearance_theme_count()
 *
 * Returns: the scheme at @n, in the order a client should offer them
 */
ClawtTheme   clawt_appearance_theme_nth(guint n);

/**
 * clawt_appearance_theme_nick:
 * @theme: a #ClawtTheme
 *
 * The stable spelling, as written to disk and to a cookie.
 *
 * Returns: (transfer none): the nick, never %NULL
 */
const gchar *clawt_appearance_theme_nick(ClawtTheme theme);

/**
 * clawt_appearance_theme_label:
 * @theme: a #ClawtTheme
 *
 * What to call it on screen.
 *
 * Returns: (transfer none): the label, never %NULL
 */
const gchar *clawt_appearance_theme_label(ClawtTheme theme);

/**
 * clawt_appearance_theme_from_nick:
 * @nick: (nullable): a spelling from disk, a cookie or a form
 *
 * An unrecognised nick is %CLAWT_THEME_SYSTEM rather than an error, so a
 * palette written by a newer build degrades to the desktop's own scheme
 * instead of failing to load.
 *
 * Returns: the scheme
 */
ClawtTheme   clawt_appearance_theme_from_nick(const gchar *nick);

gboolean     clawt_appearance_theme_has_palette(ClawtTheme theme);

/**
 * clawt_appearance_theme_is_dark:
 * @theme: a #ClawtTheme
 *
 * Which scheme @theme needs underneath it.  A palette is drawn for one
 * of the two, and over the other one libadwaita's own colours fight it
 * on every widget the palette does not name.
 *
 * Meaningless for %CLAWT_THEME_SYSTEM, which has no answer -- the
 * desktop's preference is the answer, and the caller already has it.
 *
 * Returns: %TRUE if @theme needs the dark scheme
 */
gboolean     clawt_appearance_theme_is_dark(ClawtTheme theme);

/**
 * clawt_appearance_get_font:
 * @self: a #ClawtAppearance
 *
 * Returns: (nullable): the interface font family, or %NULL for the
 *   system's
 */
const gchar *clawt_appearance_get_font(ClawtAppearance *self);
void         clawt_appearance_set_font(ClawtAppearance *self,
                                       const gchar     *family);

/**
 * clawt_appearance_get_font_size:
 * @self: a #ClawtAppearance
 *
 * Returns: the interface font size in points, or 0 for the system's
 */
gdouble clawt_appearance_get_font_size(ClawtAppearance *self);
void    clawt_appearance_set_font_size(ClawtAppearance *self, gdouble points);

/**
 * clawt_appearance_get_monospace_font:
 * @self: a #ClawtAppearance
 *
 * The font for code blocks, inline code and the exec console.
 *
 * Returns: (nullable): the family, or %NULL for the system's monospace
 */
const gchar *clawt_appearance_get_monospace_font(ClawtAppearance *self);
void         clawt_appearance_set_monospace_font(ClawtAppearance *self,
                                                 const gchar     *family);

gdouble clawt_appearance_get_monospace_size(ClawtAppearance *self);
void    clawt_appearance_set_monospace_size(ClawtAppearance *self,
                                            gdouble          points);

/**
 * clawt_appearance_palette_dir:
 *
 * Where palettes live: `$XDG_CONFIG_HOME/clawtilla/palettes`.
 *
 * A palette used to be a fourth value of an enum, which meant adding
 * one was a code change and a rebuild, and adjusting one you mostly
 * liked was not possible at all.  Every other part of the appearance
 * had become configuration; colour was still the exception, and it is
 * the part people most want to touch.
 *
 * Returns: (transfer full): the directory, which need not exist
 */
gchar *clawt_appearance_palette_dir(void);

/**
 * clawt_appearance_reload_palettes:
 *
 * Rescans the palette directory.
 *
 * Discovery is cached, because both clients walk the scheme list every
 * time they build a settings page and a readdir per keystroke would be
 * absurd.  Called once at startup; call it again after writing a
 * palette if you want it to appear without a restart.
 *
 * Returns: how many palettes were found
 */
guint clawt_appearance_reload_palettes(void);

/**
 * clawt_appearance_palette_missing:
 * @css: (nullable): a palette stylesheet
 *
 * Which of libadwaita's colours @css does not define.
 *
 * A palette re-colours libadwaita by redefining its named colours, so
 * every name it leaves out keeps the stock GNOME value -- one widget in
 * the wrong grey in a window that is otherwise right, with nothing
 * anywhere to say why.  That is how the alerts panel came to be drawn in
 * `--secondary-sidebar-bg-color` while every palette in the tree had
 * never heard of it.
 *
 * Both dialects count: `@define-color window_bg_color ...` and
 * `--window-bg-color: ...` are the same statement, and a palette written
 * in either is complete.
 *
 * Returns: (transfer full) (array zero-terminated=1): the colours not
 *   named, empty when the palette is complete
 */
gchar **clawt_appearance_palette_missing(const gchar *css);

/**
 * clawt_appearance_scheme_count:
 *
 * How many colour schemes there are: the built-in modes, plus every
 * palette found on disk.
 *
 * This is the list both clients build their control from.  It is keyed
 * by *nick* rather than by #ClawtTheme because a palette read from a
 * file has no enum value -- and the nick is what was already stored in
 * the appearance file and in the web client's cookie, so nothing about
 * how a choice is remembered had to change.
 *
 * Returns: the number of schemes
 */
guint clawt_appearance_scheme_count(void);

/**
 * clawt_appearance_scheme_nth_nick:
 * @n: an index below clawt_appearance_scheme_count()
 *
 * Returns: (transfer none): the nick, stable for the process
 */
const gchar *clawt_appearance_scheme_nth_nick(guint n);

/**
 * clawt_appearance_scheme_nth_label:
 * @n: an index below clawt_appearance_scheme_count()
 *
 * Returns: (transfer none): what to show a person
 */
const gchar *clawt_appearance_scheme_nth_label(guint n);

/**
 * clawt_appearance_get_scheme:
 * @self: a #ClawtAppearance
 *
 * The chosen scheme's nick, whether it is built in or from a file.
 *
 * Returns: (transfer none): the nick, never %NULL
 */
const gchar *clawt_appearance_get_scheme(ClawtAppearance *self);

/**
 * clawt_appearance_set_scheme:
 * @self: a #ClawtAppearance
 * @nick: (nullable): a nick from the scheme list
 *
 * A nick this build does not know becomes "system" rather than an
 * error -- the same answer a config naming a palette that has since
 * been deleted gets.  Somebody who removes a palette file should find
 * the client following their desktop again, not refusing to start.
 */
void clawt_appearance_set_scheme(ClawtAppearance *self, const gchar *nick);

/**
 * clawt_appearance_get_palette_css:
 * @self: a #ClawtAppearance
 *
 * The stylesheet of a palette read from a file, or %NULL when the
 * chosen scheme is one of the built-in ones.
 *
 * Separate from clawt_appearance_to_css() because the two clients need
 * it at different moments: the GTK client folds it into the one sheet
 * it loads, and the web client emits it as its own block before the
 * reader's overrides so those still win on a specificity tie.
 *
 * Returns: (transfer none) (nullable): the sheet
 */
const gchar *clawt_appearance_get_palette_css(ClawtAppearance *self);

/**
 * clawt_appearance_get_scheme_css:
 * @self: a #ClawtAppearance
 *
 * The colours of whichever scheme @self names, in the palette vocabulary:
 * a palette file's own CSS, or a built-in palette's (Catppuccin Mocha).
 *
 * clawt_appearance_get_palette_css() answers only for a palette found on
 * disk, which is what GTK and the web client need -- a built-in palette
 * reaches them through clawt_appearance_to_css().  clawtilla-lrg reads
 * colours one by one with clawt_palette_color() and needs both kinds
 * from one place, or a built-in palette is silently drawn as stock.
 *
 * Returns: (transfer none) (nullable): the CSS, or %NULL for a scheme
 *   with no palette of its own (system, light, dark)
 */
const gchar *clawt_appearance_get_scheme_css(ClawtAppearance *self);

/**
 * ClawtMeasureUnit:
 * @CLAWT_MEASURE_DEFAULT: follow the shipped column
 * @CLAWT_MEASURE_PERCENT: a share of the width the window has to give
 * @CLAWT_MEASURE_COLUMNS: a character count, whatever the font
 * @CLAWT_MEASURE_PIXELS: an absolute width
 *
 * What the measure's number means.
 *
 * It was pixels and only pixels, which is the one unit that is wrong on
 * every screen but the one it was typed on: a column that fits a laptop
 * leaves two thirds of a 4K panel empty, and the reader who wants the
 * conversation to use the display has no way to say so once rather than
 * once per machine.
 *
 * %CLAWT_MEASURE_PERCENT is the answer to that and is what the client
 * ships -- the column grows with the window, so there is nothing to
 * revisit when the window changes.  %CLAWT_MEASURE_COLUMNS is the
 * answer to the other half: typography's own unit is characters a line,
 * and a reader who wants 80 of them should not have to convert that to
 * pixels and then convert it again after changing their font.
 * %CLAWT_MEASURE_PIXELS stays because it is what an existing appearance
 * file says, and because somebody matching another window wants exactly
 * it.
 *
 * The unit travels *with* the number, in one self-describing spelling
 * (`90%`, `80ch`, `640px`), so a bare integer in a file written before
 * this still reads as the pixels it always was.  A separate `unit:` key
 * would have made an old file's 640 mean 640 percent the moment the new
 * key defaulted to anything but pixels.
 */
typedef enum {
    CLAWT_MEASURE_DEFAULT = 0,
    CLAWT_MEASURE_PERCENT,
    CLAWT_MEASURE_COLUMNS,
    CLAWT_MEASURE_PIXELS
} ClawtMeasureUnit;

/**
 * CLAWT_APPEARANCE_MIN_MEASURE:
 * CLAWT_APPEARANCE_MAX_MEASURE:
 *
 * The bounds a transcript column is clamped to, in pixels.
 *
 * This file invites hand-editing, and a 40 or a 4000 in it would make
 * the conversation unreadable and leave no obvious way back -- the same
 * reason font sizes are clamped rather than refused.  The lower bound is
 * about twenty characters at an ordinary size; the upper is past the
 * point where a wider column stops being a column.
 */
#define CLAWT_APPEARANCE_MIN_MEASURE 320
#define CLAWT_APPEARANCE_MAX_MEASURE 1600

/**
 * CLAWT_APPEARANCE_MIN_SIDEBAR_WIDTH:
 * CLAWT_APPEARANCE_MAX_SIDEBAR_WIDTH:
 * CLAWT_APPEARANCE_MIN_CONTENT_WIDTH:
 *
 * Bounds for `sidebar_width`, in logical pixels.
 *
 * 180 is the narrowest the fleet list stays readable, and it is also
 * libadwaita's own floor, so a saved width can never ask the GTK client
 * for a sidebar the split view will refuse.  640 is as wide as a list
 * should get before it is a second page.  The content floor is what a
 * conversation still needs beside the list: a wide preference on a
 * smaller window is narrowed for that window, and the stored number is
 * left alone so the next wider window gets it back.
 */
#define CLAWT_APPEARANCE_MIN_SIDEBAR_WIDTH 180
#define CLAWT_APPEARANCE_MAX_SIDEBAR_WIDTH 640
#define CLAWT_APPEARANCE_MIN_CONTENT_WIDTH 400

/**
 * CLAWT_APPEARANCE_MIN_PERCENT:
 * CLAWT_APPEARANCE_MAX_PERCENT:
 *
 * The bounds on a share of the available width.
 *
 * 100 is permitted and means it: a reader who wants the text edge to
 * edge may have it.  The floor is where a column stops being one.
 */
#define CLAWT_APPEARANCE_MIN_PERCENT 20
#define CLAWT_APPEARANCE_MAX_PERCENT 100

/**
 * CLAWT_APPEARANCE_MIN_COLUMNS:
 * CLAWT_APPEARANCE_MAX_COLUMNS:
 *
 * The bounds on a character count.  Continuous prose reads comfortably
 * at 45 to 90; the range is wider than that on purpose, because a
 * transcript is not only prose and somebody reading diffs wants more.
 */
#define CLAWT_APPEARANCE_MIN_COLUMNS 20
#define CLAWT_APPEARANCE_MAX_COLUMNS 240

/**
 * CLAWT_APPEARANCE_DEFAULT_PERCENT:
 *
 * The shipped column: nine tenths of whatever the window has to give.
 *
 * One number, read by both clients through
 * clawt_measure_resolve_px() and clawt_measure_to_css(), rather than a
 * pixel constant in the GTK client and a rem in the web sheet -- which
 * is what those two were, and they were not even the same column.
 *
 * It is deliberately not written into anybody's appearance file.  A
 * value stored there would freeze, so a later change to the shipped
 * column would reach nobody who had ever opened the dialog; that is the
 * same rule every other field here follows, one layer up.
 */
#define CLAWT_APPEARANCE_DEFAULT_PERCENT 90

/**
 * clawt_measure_unit_count:
 *
 * How many units a reader may choose between.
 *
 * Both clients build their control by walking this rather than naming
 * the units, for the reason the colour schemes already record: two
 * hand-written lists is how a value came to be selectable in one client
 * and not the other, with nothing to say so.
 *
 * Returns: the number of units
 */
guint clawt_measure_unit_count(void);

/**
 * clawt_measure_unit_nth:
 * @n: an index below clawt_measure_unit_count()
 *
 * Returns: the unit at @n, in the order a client should offer them
 */
ClawtMeasureUnit clawt_measure_unit_nth(guint n);

/**
 * clawt_measure_unit_nick:
 * @unit: a #ClawtMeasureUnit
 *
 * Returns: (transfer none): the stable spelling, never %NULL
 */
const gchar *clawt_measure_unit_nick(ClawtMeasureUnit unit);

/**
 * clawt_measure_unit_label:
 * @unit: a #ClawtMeasureUnit
 *
 * Returns: (transfer none): what to call it on screen, never %NULL
 */
const gchar *clawt_measure_unit_label(ClawtMeasureUnit unit);

/**
 * clawt_measure_unit_from_nick:
 * @nick: (nullable): a spelling from a form or a file
 *
 * An unrecognised nick is %CLAWT_MEASURE_DEFAULT rather than an error,
 * so a unit written by a newer build degrades to the shipped column.
 *
 * Returns: the unit
 */
ClawtMeasureUnit clawt_measure_unit_from_nick(const gchar *nick);

/**
 * clawt_measure_unit_min:
 * @unit: a #ClawtMeasureUnit
 *
 * Returns: the smallest amount @unit accepts, or 0 for
 *   %CLAWT_MEASURE_DEFAULT, which carries no amount
 */
gint clawt_measure_unit_min(ClawtMeasureUnit unit);

/**
 * clawt_measure_unit_max:
 * @unit: a #ClawtMeasureUnit
 *
 * Returns: the largest amount @unit accepts, or 0 for
 *   %CLAWT_MEASURE_DEFAULT
 */
gint clawt_measure_unit_max(ClawtMeasureUnit unit);

/**
 * clawt_measure_unit_preset:
 * @unit: a #ClawtMeasureUnit
 *
 * A sensible amount to start from when somebody picks @unit.
 *
 * Switching from pixels to characters wants a *character* count, not
 * the old pixel number clamped into range -- 640 pixels arriving as 240
 * characters is a column nobody chose and would have to be undone
 * before the control could be used.  So the amount is seeded from here
 * on a unit change rather than carried across.
 *
 * The percent preset is %CLAWT_APPEARANCE_DEFAULT_PERCENT, so picking
 * "share of the window" by hand lands on the shipped column exactly.
 *
 * Returns: the amount, or 0 for %CLAWT_MEASURE_DEFAULT
 */
gint clawt_measure_unit_preset(ClawtMeasureUnit unit);

/**
 * clawt_measure_unit_step:
 * @unit: a #ClawtMeasureUnit
 *
 * How far one step of a control moves the amount.  A pixel width wants
 * a coarser step than a percentage, and a client deciding that for
 * itself is one more thing the two could disagree about.
 *
 * Returns: the step, at least 1
 */
gint clawt_measure_unit_step(ClawtMeasureUnit unit);

/**
 * clawt_measure_parse:
 * @text: (nullable): a spelling such as `90%`, `80ch`, `640px` or `""`
 * @unit: (out): the unit read
 * @amount: (out): the amount read, clamped into @unit's range
 *
 * The one reader of a measure, used by the appearance file and by the
 * web client's cookie.  Two readers of a self-describing value is how
 * one of them comes to accept a spelling the other silently drops.
 *
 * A bare integer is pixels, because that is what a bare integer has
 * always meant in this file.  Anything unrecognised, empty or
 * non-positive is %CLAWT_MEASURE_DEFAULT with an amount of 0 -- a
 * measure nobody can read is the shipped column, never a refusal, since
 * this is a preference and not a fleet setting.
 *
 * Returns: %TRUE when @text named a unit and an amount this build
 *   understands, %FALSE when it fell back to the default
 */
gboolean clawt_measure_parse(const gchar      *text,
                             ClawtMeasureUnit *unit,
                             gint             *amount);

/**
 * clawt_measure_to_string:
 * @unit: a #ClawtMeasureUnit
 * @amount: the amount
 *
 * The inverse of clawt_measure_parse().
 *
 * Returns: (transfer full): the spelling, or an empty string for
 *   %CLAWT_MEASURE_DEFAULT
 */
gchar *clawt_measure_to_string(ClawtMeasureUnit unit, gint amount);

/**
 * clawt_measure_to_css:
 * @unit: a #ClawtMeasureUnit
 * @amount: the amount
 * @inset: (nullable): a CSS length expression for the leading inset a
 *   body takes inside the column, such as `var(--chat-gutter)`
 *
 * The measure as a CSS `max-width` value.
 *
 * `ch` is why this is worth having rather than emitting pixels: the
 * browser resolves a character count against the element's own font, so
 * a reader who then changes their font size keeps the column they asked
 * for.  @inset is added to it because a character count is about the
 * *text*, and a body starts a gutter in from the column's edge -- 80
 * columns that included the avatar gutter would be 74 characters of
 * words, and quietly wrong by a different amount at every font size.
 *
 * Returns: (transfer full) (nullable): the value, or %NULL for
 *   %CLAWT_MEASURE_DEFAULT, which emits no declaration at all
 */
gchar *clawt_measure_to_css(ClawtMeasureUnit  unit,
                            gint              amount,
                            const gchar      *inset);

/**
 * clawt_measure_resolve_px:
 * @unit: a #ClawtMeasureUnit
 * @amount: the amount
 * @available: the width the column has to sit in, or 0 if not laid out
 *   yet
 * @char_width: the rendered advance of the digit zero, for
 *   %CLAWT_MEASURE_COLUMNS
 * @inset: the leading inset a body takes inside the column, in pixels
 *
 * The measure in pixels, for a toolkit that takes a number rather than
 * a stylesheet -- which is what AdwClamp does, and the reason this
 * exists beside clawt_measure_to_css() instead of one of the two
 * covering both clients.
 *
 * A percentage of nothing is not zero: with no allocation yet the
 * answer is the reference column, so a clamp built before its first
 * size-allocate holds something sensible rather than collapsing to a
 * sliver for one frame.
 *
 * @char_width is the digit zero on purpose, because that is what CSS
 * defines `ch` as and `ch` is what the web client renders a character
 * count with.  An *average* character width is the obvious alternative
 * and would have made one setting mean two different columns: measured
 * against real GTK4 in Adwaita Sans, Pango's average is 7.156px and its
 * zero is 9.253px, so "80 characters a line" would have come out 29%
 * narrower in the GTK client than in the browser, with nothing anywhere
 * to say so.
 *
 * The result is floored at %CLAWT_APPEARANCE_MIN_MEASURE but never
 * capped above @available, and there is deliberately no upper bound: a
 * reader who asked for nine tenths of a very wide display asked for
 * exactly that, and clamping it back would be a control that reports a
 * setting it did not apply.
 *
 * Returns: the column width in pixels, always positive
 */
gint clawt_measure_resolve_px(ClawtMeasureUnit unit,
                              gint             amount,
                              gint             available,
                              gdouble          char_width,
                              gint             inset);

/**
 * CLAWT_APPEARANCE_MAX_RUN_SPACING:
 *
 * The largest gap between runs, in pixels.  No lower bound beyond zero,
 * which means "unset" -- a person who wants runs touching may have them.
 */
#define CLAWT_APPEARANCE_MAX_RUN_SPACING 96

/**
 * clawt_appearance_get_measure_unit:
 * @self: a #ClawtAppearance
 *
 * What the transcript column is expressed in.
 *
 * The measure was a constant in C, so the one thing about the reading
 * experience most likely to be wrong for a given person and screen was
 * the one thing they could not change.  Whatever number is chosen is
 * right for one reader on one display: a measure the reader can adjust
 * is strictly better than a measure that is correct for whoever picked
 * it.
 *
 * %CLAWT_MEASURE_DEFAULT means defer, exactly as an unset font does,
 * and for the same reason -- a value naming the current default would
 * freeze it, so a later change to the shipped measure would not reach
 * anyone who had ever opened this dialog.
 *
 * Returns: the unit
 */
ClawtMeasureUnit clawt_appearance_get_measure_unit(ClawtAppearance *self);

/**
 * clawt_appearance_get_measure_amount:
 * @self: a #ClawtAppearance
 *
 * The number the unit applies to, or 0 when the unit is
 * %CLAWT_MEASURE_DEFAULT.
 *
 * Meaningless on its own: 90 is nine tenths of the window or ninety
 * pixels depending on the unit beside it, which is why the two are
 * never stored apart and never written apart.
 *
 * Returns: the amount
 */
gint clawt_appearance_get_measure_amount(ClawtAppearance *self);

/**
 * clawt_appearance_set_measure:
 * @self: a #ClawtAppearance
 * @unit: a #ClawtMeasureUnit
 * @amount: the amount, clamped into @unit's range
 *
 * An @amount at or below zero is %CLAWT_MEASURE_DEFAULT whatever @unit
 * said, so "clear it" needs no separate call and a spin button that can
 * reach 0 means what a reader expects it to.
 */
void clawt_appearance_set_measure(ClawtAppearance *self,
                                  ClawtMeasureUnit unit,
                                  gint             amount);

/**
 * clawt_appearance_get_run_spacing:
 * @self: a #ClawtAppearance
 *
 * The gap between one run of messages and the next, in pixels, or 0 to
 * follow the shipped value.
 *
 * Separate from the measure because they answer different complaints.
 * A column too wide is tiring to read; runs too close together stop
 * reading as separate turns, which is the whole point of grouping them.
 *
 * Returns: the gap in pixels, or 0
 */
gint clawt_appearance_get_run_spacing(ClawtAppearance *self);
void clawt_appearance_set_run_spacing(ClawtAppearance *self, gint pixels);

/**
 * clawt_appearance_get_show_descriptions:
 * @self: a #ClawtAppearance
 *
 * Whether the agent list writes each agent's description under its
 * name, or keeps it for the pointer.
 *
 * On by default, which is the one field here that does *not* mean
 * "defer to the system" when it is zeroed -- a boolean has no third
 * state to spend on deferring.  So what is stored is the negation:
 * an appearance nobody has touched shows descriptions, exactly as the
 * clients always have, and a field added later still defaults to the
 * shipped behaviour rather than to whatever the author had in mind.
 *
 * Off does not mean the description is gone.  It moves to the row's
 * tooltip in the GTK client and its `title` in the web one, because
 * a description somebody wrote and cannot reach is worse than a list
 * that is a little long: the reason this setting exists is that a
 * fleet of ten agents with a paragraph each does not fit on a screen,
 * not that the paragraphs are unwanted.
 *
 * Returns: %TRUE when the description is drawn in the row
 */
gboolean clawt_appearance_get_show_descriptions(ClawtAppearance *self);
void     clawt_appearance_set_show_descriptions(ClawtAppearance *self,
                                                gboolean         show);

/**
 * clawt_appearance_get_sidebar_collapsed:
 * @self: a #ClawtAppearance
 *
 * Whether the person hid the fleet sidebar, as `sidebar_collapsed` in
 * `appearance.yaml`.  Off by default, and only a recognisable "on"
 * (true, yes, 1) reads as on: a typo must not take the fleet out of
 * the window.  The GTK and libregnum clients save it when the sidebar
 * is hidden or shown; the web client has no desktop collapse.  It
 * describes a wide window: a narrow one hides the sidebar regardless,
 * and its toggle opens it as a drawer over the page.
 *
 * Returns: %TRUE when the sidebar is hidden
 */
gboolean clawt_appearance_get_sidebar_collapsed(ClawtAppearance *self);

/**
 * clawt_appearance_set_sidebar_collapsed:
 * @self: a #ClawtAppearance
 * @collapsed: whether the fleet sidebar is hidden
 *
 * See clawt_appearance_get_sidebar_collapsed().
 */
void     clawt_appearance_set_sidebar_collapsed(ClawtAppearance *self,
                                                gboolean         collapsed);

/**
 * clawt_appearance_get_sidebar_width:
 * @self: a #ClawtAppearance
 *
 * The fleet sidebar's width in logical pixels, as `sidebar_width` in
 * `appearance.yaml`.  0, the default, means each client keeps the width
 * it had before this was a setting: the GTK client's libadwaita fraction
 * and the libregnum client's 340.  A number is clamped to
 * %CLAWT_APPEARANCE_MIN_SIDEBAR_WIDTH and
 * %CLAWT_APPEARANCE_MAX_SIDEBAR_WIDTH.  The web client does not read this
 * file; it keeps the same idea in the browser's local storage.
 *
 * Returns: the saved width, or 0 for the client's own default
 */
gint clawt_appearance_get_sidebar_width(ClawtAppearance *self);

/**
 * clawt_appearance_set_sidebar_width:
 * @self: a #ClawtAppearance
 * @pixels: the fleet sidebar's width, or 0 for the client's own default
 *
 * See clawt_appearance_get_sidebar_width().  Zero and anything below it
 * store 0 rather than the minimum, so a reset is distinguishable from a
 * sidebar that was dragged to the floor.
 */
void clawt_appearance_set_sidebar_width(ClawtAppearance *self, gint pixels);

/**
 * clawt_appearance_fit_sidebar_width:
 * @stored: the saved width, or 0 for the client's own default
 * @total: the window width in the same pixels, or 0 when it is not known
 *
 * Narrows a saved sidebar so the page beside it keeps
 * %CLAWT_APPEARANCE_MIN_CONTENT_WIDTH.  Does not change what is stored:
 * a window that is briefly narrow must not overwrite a wider preference.
 * 0 stays 0.
 *
 * Returns: the width to apply, or 0 when @stored is 0
 */
gint clawt_appearance_fit_sidebar_width(gint stored, gint total);

/**
 * clawt_appearance_get_office_mode:
 * @self: a #ClawtAppearance
 *
 * How clawtilla-gtk's Office page draws the office, as `office_view` in
 * `appearance.yaml` (`2d` or `3d`).  2D by default.  The page saves it
 * when the 2D / 3D switch is used; a world with no 3D level is drawn in
 * 2D whatever this says, and the saved choice is kept for the next world
 * that has one.
 *
 * Returns: the mode
 */
ClawtOfficeViewMode clawt_appearance_get_office_mode(ClawtAppearance *self);

/**
 * clawt_appearance_set_office_mode:
 * @self: a #ClawtAppearance
 * @mode: 2D or 3D
 *
 * See clawt_appearance_get_office_mode().
 */
void clawt_appearance_set_office_mode(ClawtAppearance     *self,
                                      ClawtOfficeViewMode  mode);

/**
 * clawt_appearance_get_office_zoom:
 * @self: a #ClawtAppearance
 *
 * How far the Office page's map is zoomed, as `office_zoom` in
 * `appearance.yaml` (`fit`, `pixel`, `1x` or `2x`; `pixel-perfect`
 * reads as `pixel`).  Fit by default.
 *
 * Returns: the zoom
 */
ClawtOfficeZoom clawt_appearance_get_office_zoom(ClawtAppearance *self);

/**
 * clawt_appearance_set_office_zoom:
 * @self: a #ClawtAppearance
 * @zoom: the zoom
 *
 * See clawt_appearance_get_office_zoom().
 */
void clawt_appearance_set_office_zoom(ClawtAppearance *self,
                                      ClawtOfficeZoom  zoom);

/**
 * clawt_appearance_get_office_usage:
 * @self: a #ClawtAppearance
 *
 * Where the Office page shows what each provider login has left, as
 * `office_usage` in `appearance.yaml` (`world`, `corner` or `off`).  On
 * the wall the pack tags `usage_board` by default.
 *
 * Returns: the placement
 */
ClawtOfficeUsagePlacement clawt_appearance_get_office_usage(ClawtAppearance *self);

/**
 * clawt_appearance_set_office_usage:
 * @self: a #ClawtAppearance
 * @usage: the placement
 *
 * See clawt_appearance_get_office_usage().
 */
void clawt_appearance_set_office_usage(ClawtAppearance           *self,
                                       ClawtOfficeUsagePlacement  usage);

/**
 * clawt_appearance_get_animate_faces:
 * @self: a #ClawtAppearance
 *
 * Whether generated faces blink and follow the pointer with their eyes,
 * as `animate_faces` in `appearance.yaml`.  On by default; only a
 * recognisable "off" (false, no, 0) turns it off.  Off draws every face
 * at rest.  GTK also honours the desktop's animation setting, and the
 * web client the browser's `prefers-reduced-motion`, whatever this says.
 *
 * Returns: %TRUE when faces move
 */
gboolean clawt_appearance_get_animate_faces(ClawtAppearance *self);

/**
 * clawt_appearance_set_animate_faces:
 * @self: a #ClawtAppearance
 * @animate: whether faces blink and follow the pointer
 *
 * See clawt_appearance_get_animate_faces().
 */
void     clawt_appearance_set_animate_faces(ClawtAppearance *self,
                                            gboolean         animate);

/* ── Window buttons ───────────────────────────────────────────────── */

/**
 * ClawtWindowButtons:
 * @CLAWT_WINDOW_BUTTONS_AUTO: hidden under a tiling window manager,
 *   shown everywhere else
 * @CLAWT_WINDOW_BUTTONS_SHOW: always drawn
 * @CLAWT_WINDOW_BUTTONS_HIDE: never drawn
 *
 * Whether clawtilla-gtk and clawtilla-lrg draw the minimize, maximize
 * and close buttons, as `window_buttons` in `appearance.yaml`.
 *
 * A tiling window manager -- gowl (standalone or `cmacs --gowl`), sway,
 * Hyprland, niri, river, i3 and the rest -- places and closes windows
 * from the keyboard, and its users turn title bars off for exactly that
 * reason.  Buttons that minimize into nothing and maximize into the tile
 * the window already fills are clutter there, so the default hides them
 * when clawt_window_manager_tiling() finds one.  The web client draws no
 * window of its own and ignores the key.
 */
typedef enum {
    CLAWT_WINDOW_BUTTONS_AUTO = 0,
    CLAWT_WINDOW_BUTTONS_SHOW,
    CLAWT_WINDOW_BUTTONS_HIDE
} ClawtWindowButtons;

/**
 * clawt_window_buttons_count:
 *
 * Returns: how many #ClawtWindowButtons values there are
 */
guint clawt_window_buttons_count(void);

/**
 * clawt_window_buttons_nth:
 * @n: an index below clawt_window_buttons_count()
 *
 * Returns: the @n'th value, in drawing order
 */
ClawtWindowButtons clawt_window_buttons_nth(guint n);

/**
 * clawt_window_buttons_nick:
 * @buttons: a #ClawtWindowButtons
 *
 * Returns: (transfer none): the spelling written to appearance.yaml
 */
const gchar *clawt_window_buttons_nick(ClawtWindowButtons buttons);

/**
 * clawt_window_buttons_label:
 * @buttons: a #ClawtWindowButtons
 *
 * Returns: (transfer none): the name a person is shown
 */
const gchar *clawt_window_buttons_label(ClawtWindowButtons buttons);

/**
 * clawt_window_buttons_from_nick:
 * @nick: (nullable): a spelling, case-insensitive
 * @out: (out): the value
 *
 * Returns: %TRUE if @nick names a value; @out is then set
 */
gboolean clawt_window_buttons_from_nick(const gchar        *nick,
                                        ClawtWindowButtons *out);

/**
 * clawt_appearance_get_window_buttons:
 * @self: a #ClawtAppearance
 *
 * Returns: the chosen #ClawtWindowButtons; %CLAWT_WINDOW_BUTTONS_AUTO
 *   when the file does not say
 */
ClawtWindowButtons clawt_appearance_get_window_buttons(ClawtAppearance *self);

/**
 * clawt_appearance_set_window_buttons:
 * @self: a #ClawtAppearance
 * @buttons: a #ClawtWindowButtons; an unknown value is
 *   %CLAWT_WINDOW_BUTTONS_AUTO
 *
 * See #ClawtWindowButtons.
 */
void clawt_appearance_set_window_buttons(ClawtAppearance   *self,
                                         ClawtWindowButtons buttons);

/**
 * clawt_window_manager_tiling:
 * @envp: (nullable) (array zero-terminated=1): an environment to read,
 *   or %NULL for this process's own
 *
 * Which tiling window manager this session runs under, if any.
 *
 * The compositors' own IPC variables are read first, because they are
 * set only by the compositor and reach every process it starts:
 * `GOWL_SOCKET` (gowl, and `cmacs --gowl`, which sets it from
 * cmacs-gowl.el), `SWAYSOCK`, `HYPRLAND_INSTANCE_SIGNATURE`,
 * `NIRI_SOCKET` and `I3SOCK`.  That order matters for a nested session:
 * gowl running inside GNOME passes on GNOME's `XDG_CURRENT_DESKTOP`,
 * yet the windows it starts are tiled by gowl.
 *
 * Then every name in `XDG_CURRENT_DESKTOP` (colon-separated),
 * `XDG_SESSION_DESKTOP` and `DESKTOP_SESSION`, case-insensitively,
 * against a list of tiling window managers.  A desktop that merely
 * offers tiling as an option (GNOME, KDE, COSMIC) is not on it: their
 * windows float by default and keep their buttons.
 *
 * Returns: (transfer none) (nullable): the window manager's name, or
 *   %NULL when none was found
 */
const gchar *clawt_window_manager_tiling(const gchar * const *envp);

/**
 * clawt_window_buttons_shown:
 * @buttons: the chosen #ClawtWindowButtons
 * @envp: (nullable) (array zero-terminated=1): an environment to read,
 *   or %NULL for this process's own
 *
 * Resolves %CLAWT_WINDOW_BUTTONS_AUTO against
 * clawt_window_manager_tiling(); the other two values answer themselves.
 *
 * Returns: %TRUE when the window should draw its buttons
 */
gboolean clawt_window_buttons_shown(ClawtWindowButtons  buttons,
                                    const gchar * const *envp);

/**
 * clawt_appearance_to_css:
 * @self: a #ClawtAppearance
 *
 * The stylesheet that applies these fonts.
 *
 * Emitted rather than applied so it can be asserted on without a display
 * -- which is the only way to check that an unset value produces *no*
 * rule at all, and therefore that the desktop's own font still wins.
 *
 * Returns: (transfer full): CSS, empty when nothing is set
 */
gchar *clawt_appearance_to_css(ClawtAppearance *self);

/**
 * clawt_appearance_default_path:
 *
 * Returns: (transfer full): `$XDG_CONFIG_HOME/clawtilla/appearance.yaml`
 */
gchar *clawt_appearance_default_path(void);

/**
 * clawt_appearance_parse:
 * @text: the contents of an appearance file
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the settings, or %NULL on a parse
 *   error
 */
ClawtAppearance *clawt_appearance_parse(const gchar *text, GError **error);

/**
 * clawt_appearance_to_data:
 * @self: a #ClawtAppearance
 *
 * Returns: (transfer full): the file contents
 */
gchar *clawt_appearance_to_data(ClawtAppearance *self);

/**
 * clawt_appearance_load:
 * @path: (nullable): the file, or %NULL for the default
 * @error: (out) (optional): return location for a #GError
 *
 * Blocks while the file is read and parsed. Tests call this, and so does
 * anything that is not a UI thread. The GTK and libregnum clients use
 * clawt_appearance_load_async().
 *
 * A missing file is the defaults rather than an error: never having
 * opened the dialog is the ordinary state.
 *
 * Returns: (transfer full) (nullable): the settings, or %NULL if the file
 *   exists and could not be read
 */
ClawtAppearance *clawt_appearance_load(const gchar *path, GError **error);

/**
 * clawt_appearance_save:
 * @self: a #ClawtAppearance
 * @path: (nullable): the file, or %NULL for the default
 * @error: (out) (optional): return location for a #GError
 *
 * Blocks while the file is written. Tests call this. A UI thread uses
 * #ClawtAppearanceWriter, which debounces and writes on a worker.
 *
 * Returns: %TRUE if written
 */
gboolean clawt_appearance_save(ClawtAppearance *self,
                               const gchar     *path,
                               GError         **error);

/**
 * clawt_appearance_load_async:
 * @path: (nullable) (type filename): the file, or %NULL for the default
 * @cancellable: (nullable): a #GCancellable, unused by the read itself
 * @callback: (scope async) (closure user_data): called on the
 *   thread-default main context
 * @user_data: data for @callback
 *
 * Reads and parses the file on a worker thread. The calling thread does
 * not open it. A missing file yields the defaults, as
 * clawt_appearance_load().
 */
void clawt_appearance_load_async(const gchar         *path,
                                 GCancellable        *cancellable,
                                 GAsyncReadyCallback  callback,
                                 gpointer             user_data);

/**
 * clawt_appearance_load_finish:
 * @result: a #GAsyncResult from clawt_appearance_load_async()
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the settings
 */
ClawtAppearance *clawt_appearance_load_finish(GAsyncResult  *result,
                                              GError       **error);

/**
 * clawt_appearance_user_css_path:
 *
 * Where the person's own stylesheet lives:
 * `$XDG_CONFIG_HOME/clawtilla/style.css`. Builds the name only; nothing
 * is opened.
 *
 * Returns: (transfer full) (type filename): the path
 */
gchar *clawt_appearance_user_css_path(void);

/**
 * clawt_appearance_load_user_css_async:
 * @path: (nullable) (type filename): the stylesheet, or %NULL for
 *   clawt_appearance_user_css_path()
 * @cancellable: (nullable): a #GCancellable, unused by the read itself
 * @callback: (scope async) (closure user_data): called on the
 *   thread-default main context
 * @user_data: data for @callback
 *
 * Reads the person's stylesheet on a worker thread, so a home directory
 * on a slow or network filesystem stalls the worker and not the window
 * (VENTURE #414). The calling thread neither stats nor opens the file.
 */
void clawt_appearance_load_user_css_async(const gchar         *path,
                                          GCancellable        *cancellable,
                                          GAsyncReadyCallback  callback,
                                          gpointer             user_data);

/**
 * clawt_appearance_load_user_css_finish:
 * @result: a #GAsyncResult from clawt_appearance_load_user_css_async()
 * @error: (out) (optional): return location for a #GError
 *
 * A missing file is %NULL with no error: not having a stylesheet is the
 * normal case, not a misconfiguration. Anything that is not a regular
 * file -- a directory where the file should be -- is treated the same.
 *
 * Returns: (transfer full) (nullable): the stylesheet's text, or %NULL
 *   when there is none or it could not be read (@error says which)
 */
gchar *clawt_appearance_load_user_css_finish(GAsyncResult  *result,
                                             GError       **error);

/**
 * clawt_appearance_set_from:
 * @dest: the settings a window already holds
 * @src: the settings to copy in
 *
 * Replaces @dest's fields with @src's. The pointer stays, so a page that
 * already holds it keeps a live object when a load lands.
 */
void clawt_appearance_set_from(ClawtAppearance *dest,
                               ClawtAppearance *src);

/**
 * clawt_appearance_merge_edits:
 * @base: the loaded settings, modified in place
 * @baseline: the defaults the window started from
 * @edited: what the window holds after a local edit
 *
 * Copies onto @base each field of @edited that differs from @baseline.
 * An edit made before the file was read survives the load. A field
 * nobody touched keeps what the file said.
 */
void clawt_appearance_merge_edits(ClawtAppearance *base,
                                  ClawtAppearance *baseline,
                                  ClawtAppearance *edited);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtAppearance, clawt_appearance_free)

/**
 * ClawtAppearanceWriter: (skip)
 *
 * Debounced writer for one appearance file. The main thread copies the
 * latest text and arms a timeout. The timeout hands that text to one
 * worker. A change that arrives while the worker is in the file replaces
 * the pending text, and that text is what the next write stores. The
 * worker never touches a widget.
 *
 * clawt_appearance_writer_free() does not wait. Text still pending is
 * handed to a worker, unless the writer is held for the initial load,
 * in which case it is dropped so a default snapshot cannot replace the
 * file the load has not read yet. An edit made while held is merged
 * onto the loaded settings by the client when that read lands, and
 * that merged text is written. A caller whose process would exit
 * before the worker finishes either holds its GApplication until
 * clawt_appearance_writer_set_settled_func() runs, or calls
 * clawt_appearance_writer_finish() after its main loop has returned.
 */
typedef struct _ClawtAppearanceWriter ClawtAppearanceWriter;

/**
 * clawt_appearance_writer_new: (skip)
 * @path: (nullable): the file, or %NULL for the default
 *
 * Returns: (transfer full): a writer
 */
ClawtAppearanceWriter *clawt_appearance_writer_new(const gchar *path);

/**
 * clawt_appearance_writer_free: (skip)
 * @writer: (nullable): a writer
 */
void clawt_appearance_writer_free(ClawtAppearanceWriter *writer);

/**
 * clawt_appearance_writer_finish: (skip)
 * @writer: (nullable): a writer
 * @timeout_ms: how long to pump before giving up
 *
 * Drops the delay, starts a pending write the way free() does, and
 * pumps this thread's main context until that write is idle or
 * @timeout_ms passes. Then frees @writer.
 *
 * Only after the caller's main loop has returned. The pump is the
 * teardown drain, not a frame of that loop. The GTK client does not
 * call this; it holds its GApplication instead.
 */
void clawt_appearance_writer_finish(ClawtAppearanceWriter *writer,
                                    guint                  timeout_ms);

/**
 * clawt_appearance_writer_set_delay: (skip)
 * @writer: a writer
 * @delay_ms: how long after the last change before a write starts
 */
void clawt_appearance_writer_set_delay(ClawtAppearanceWriter *writer,
                                       guint                  delay_ms);

/**
 * clawt_appearance_writer_set_hold: (skip)
 * @writer: a writer
 * @hold: %TRUE to keep pending text from being written
 *
 * The initial load holds the writer. Releasing it arms the delay if
 * text is pending.
 */
void clawt_appearance_writer_set_hold(ClawtAppearanceWriter *writer,
                                      gboolean               hold);

/**
 * clawt_appearance_writer_save_soon: (skip)
 * @writer: a writer
 * @appearance: the settings to copy
 *
 * Copies @appearance on this thread. Calls inside the delay collapse
 * to one write of the latest copy.
 */
void clawt_appearance_writer_save_soon(ClawtAppearanceWriter *writer,
                                       ClawtAppearance       *appearance);

/**
 * clawt_appearance_writer_active: (skip)
 *
 * Returns: non-zero while a worker is inside the write
 */
gint clawt_appearance_writer_active(ClawtAppearanceWriter *writer);

/**
 * clawt_appearance_writer_writes_started: (skip)
 *
 * Returns: how many writes have entered the worker
 */
gint clawt_appearance_writer_writes_started(ClawtAppearanceWriter *writer);

/**
 * ClawtAppearanceWriterError: (skip)
 * @error: why the write failed
 * @user_data: the pointer given with the func
 *
 * Called on the main thread. Not called after the writer is freed.
 */
typedef void (*ClawtAppearanceWriterError)(const GError *error,
                                           gpointer      user_data);

/**
 * clawt_appearance_writer_set_error_func: (skip)
 * @writer: a writer
 * @func: (nullable): called on the main thread when a write fails
 * @user_data: (nullable): passed to @func
 */
void clawt_appearance_writer_set_error_func(ClawtAppearanceWriter      *writer,
                                            ClawtAppearanceWriterError  func,
                                            gpointer                    user_data);

/**
 * ClawtAppearanceWriterSettled: (skip)
 * @user_data: the pointer given with the func
 *
 * Called on the main thread when a write has finished and nothing
 * further is pending or in flight. Also called from free() when free
 * left nothing to write, so a hold taken for a dropped save is released.
 * Survives clawt_appearance_writer_free(); the io keeps it until the
 * last write completes.
 */
typedef void (*ClawtAppearanceWriterSettled)(gpointer user_data);

/**
 * clawt_appearance_writer_set_settled_func: (skip)
 * @writer: a writer
 * @func: (nullable): called when the writer goes idle
 * @user_data: (nullable): passed to @func
 * @destroy: (nullable): frees @user_data with the io
 */
void clawt_appearance_writer_set_settled_func(
    ClawtAppearanceWriter        *writer,
    ClawtAppearanceWriterSettled  func,
    gpointer                      user_data,
    GDestroyNotify                destroy);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtAppearanceWriter,
                              clawt_appearance_writer_free)

/* ── The libregnum client's own settings ──────────────────────────── */

/**
 * ClawtLrgMotion:
 * @CLAWT_LRG_MOTION_DEFAULT: the shipped feel (smooth)
 * @CLAWT_LRG_MOTION_NONE: no animation at all; values jump to their target
 * @CLAWT_LRG_MOTION_SNAPPY: quick, nearly critically damped
 * @CLAWT_LRG_MOTION_SMOOTH: critically damped, no overshoot
 * @CLAWT_LRG_MOTION_BOUNCY: a visible overshoot
 * @CLAWT_LRG_MOTION_WOBBLY: playful, several oscillations
 *
 * How clawtilla-lrg animates.  Read only by that client: GTK follows the
 * desktop's own animation setting and the web client the browser's
 * `prefers-reduced-motion`, and neither has springs to tune.
 *
 * Zero is "the shipped value", as everywhere in #ClawtAppearance, so a
 * file written before the key existed keeps the behaviour it had.
 * %CLAWT_LRG_MOTION_NONE is the reduced-motion setting and turns off
 * every entrance, transition, pulse and background animation, not just
 * the springs.
 */
typedef enum {
    CLAWT_LRG_MOTION_DEFAULT = 0,
    CLAWT_LRG_MOTION_NONE,
    CLAWT_LRG_MOTION_SNAPPY,
    CLAWT_LRG_MOTION_SMOOTH,
    CLAWT_LRG_MOTION_BOUNCY,
    CLAWT_LRG_MOTION_WOBBLY
} ClawtLrgMotion;

/**
 * ClawtLrgMaterial:
 * @CLAWT_LRG_MATERIAL_DEFAULT: the shipped surfaces (frosted)
 * @CLAWT_LRG_MATERIAL_FLAT: opaque surfaces, no blur -- cheapest to draw
 * @CLAWT_LRG_MATERIAL_FROSTED: blurred, translucent sidebar and header
 * @CLAWT_LRG_MATERIAL_GLASS: refractive glass with a rim light
 *
 * What clawtilla-lrg's chrome is made of.  clawtilla-lrg only.
 */
typedef enum {
    CLAWT_LRG_MATERIAL_DEFAULT = 0,
    CLAWT_LRG_MATERIAL_FLAT,
    CLAWT_LRG_MATERIAL_FROSTED,
    CLAWT_LRG_MATERIAL_GLASS
} ClawtLrgMaterial;

/**
 * ClawtLrgBackground:
 * @CLAWT_LRG_BACKGROUND_DEFAULT: the shipped background (aurora)
 * @CLAWT_LRG_BACKGROUND_NONE: the palette's window colour, still
 * @CLAWT_LRG_BACKGROUND_AURORA: slow aurora bands tinted by the accent
 * @CLAWT_LRG_BACKGROUND_MESH: a drifting mesh gradient
 * @CLAWT_LRG_BACKGROUND_PLASMA: a plasma field
 *
 * What clawtilla-lrg draws behind everything.  clawtilla-lrg only.  Each
 * animated one is dimmed toward the window colour so text keeps its
 * contrast, and holds still under %CLAWT_LRG_MOTION_NONE.
 */
typedef enum {
    CLAWT_LRG_BACKGROUND_DEFAULT = 0,
    CLAWT_LRG_BACKGROUND_NONE,
    CLAWT_LRG_BACKGROUND_AURORA,
    CLAWT_LRG_BACKGROUND_MESH,
    CLAWT_LRG_BACKGROUND_PLASMA
} ClawtLrgBackground;

/**
 * CLAWT_LRG_SCALE_MIN:
 *
 * The smallest interface scale clawtilla-lrg accepts.
 */
#define CLAWT_LRG_SCALE_MIN (0.5)

/**
 * CLAWT_LRG_SCALE_MAX:
 *
 * The largest interface scale clawtilla-lrg accepts.
 */
#define CLAWT_LRG_SCALE_MAX (3.0)

/**
 * clawt_lrg_motion_count:
 *
 * Returns: how many #ClawtLrgMotion values there are
 */
guint clawt_lrg_motion_count(void);

/**
 * clawt_lrg_motion_nth:
 * @n: an index below clawt_lrg_motion_count()
 *
 * Returns: the @n'th value, in drawing order
 */
ClawtLrgMotion clawt_lrg_motion_nth(guint n);

/**
 * clawt_lrg_motion_nick:
 * @motion: a #ClawtLrgMotion
 *
 * Returns: (transfer none): the spelling written to appearance.yaml
 */
const gchar *clawt_lrg_motion_nick(ClawtLrgMotion motion);

/**
 * clawt_lrg_motion_label:
 * @motion: a #ClawtLrgMotion
 *
 * Returns: (transfer none): the name a person is shown
 */
const gchar *clawt_lrg_motion_label(ClawtLrgMotion motion);

/**
 * clawt_lrg_motion_from_nick:
 * @nick: (nullable): a spelling, case-insensitive
 * @out: (out): the value
 *
 * Returns: %TRUE if @nick names a value; @out is then set
 */
gboolean clawt_lrg_motion_from_nick(const gchar *nick, ClawtLrgMotion *out);

/**
 * clawt_lrg_material_count:
 *
 * Returns: how many #ClawtLrgMaterial values there are
 */
guint clawt_lrg_material_count(void);

/**
 * clawt_lrg_material_nth:
 * @n: an index below clawt_lrg_material_count()
 *
 * Returns: the @n'th value, in drawing order
 */
ClawtLrgMaterial clawt_lrg_material_nth(guint n);

/**
 * clawt_lrg_material_nick:
 * @material: a #ClawtLrgMaterial
 *
 * Returns: (transfer none): the spelling written to appearance.yaml
 */
const gchar *clawt_lrg_material_nick(ClawtLrgMaterial material);

/**
 * clawt_lrg_material_label:
 * @material: a #ClawtLrgMaterial
 *
 * Returns: (transfer none): the name a person is shown
 */
const gchar *clawt_lrg_material_label(ClawtLrgMaterial material);

/**
 * clawt_lrg_material_from_nick:
 * @nick: (nullable): a spelling, case-insensitive
 * @out: (out): the value
 *
 * Returns: %TRUE if @nick names a value; @out is then set
 */
gboolean clawt_lrg_material_from_nick(const gchar      *nick,
                                      ClawtLrgMaterial *out);

/**
 * clawt_lrg_background_count:
 *
 * Returns: how many #ClawtLrgBackground values there are
 */
guint clawt_lrg_background_count(void);

/**
 * clawt_lrg_background_nth:
 * @n: an index below clawt_lrg_background_count()
 *
 * Returns: the @n'th value, in drawing order
 */
ClawtLrgBackground clawt_lrg_background_nth(guint n);

/**
 * clawt_lrg_background_nick:
 * @background: a #ClawtLrgBackground
 *
 * Returns: (transfer none): the spelling written to appearance.yaml
 */
const gchar *clawt_lrg_background_nick(ClawtLrgBackground background);

/**
 * clawt_lrg_background_label:
 * @background: a #ClawtLrgBackground
 *
 * Returns: (transfer none): the name a person is shown
 */
const gchar *clawt_lrg_background_label(ClawtLrgBackground background);

/**
 * clawt_lrg_background_from_nick:
 * @nick: (nullable): a spelling, case-insensitive
 * @out: (out): the value
 *
 * Returns: %TRUE if @nick names a value; @out is then set
 */
gboolean clawt_lrg_background_from_nick(const gchar        *nick,
                                        ClawtLrgBackground *out);

/**
 * clawt_appearance_get_lrg_motion:
 * @self: a #ClawtAppearance
 *
 * Returns: how clawtilla-lrg animates
 */
ClawtLrgMotion clawt_appearance_get_lrg_motion(ClawtAppearance *self);

/**
 * clawt_appearance_set_lrg_motion:
 * @self: a #ClawtAppearance
 * @motion: a #ClawtLrgMotion; a value the type does not have becomes
 *   %CLAWT_LRG_MOTION_DEFAULT
 */
void clawt_appearance_set_lrg_motion(ClawtAppearance *self,
                                     ClawtLrgMotion   motion);

/**
 * clawt_appearance_get_lrg_material:
 * @self: a #ClawtAppearance
 *
 * Returns: what clawtilla-lrg's chrome is made of
 */
ClawtLrgMaterial clawt_appearance_get_lrg_material(ClawtAppearance *self);

/**
 * clawt_appearance_set_lrg_material:
 * @self: a #ClawtAppearance
 * @material: a #ClawtLrgMaterial; unknown values become the default
 */
void clawt_appearance_set_lrg_material(ClawtAppearance  *self,
                                       ClawtLrgMaterial  material);

/**
 * clawt_appearance_get_lrg_background:
 * @self: a #ClawtAppearance
 *
 * Returns: what clawtilla-lrg draws behind everything
 */
ClawtLrgBackground clawt_appearance_get_lrg_background(ClawtAppearance *self);

/**
 * clawt_appearance_set_lrg_background:
 * @self: a #ClawtAppearance
 * @background: a #ClawtLrgBackground; unknown values become the default
 */
void clawt_appearance_set_lrg_background(ClawtAppearance    *self,
                                         ClawtLrgBackground  background);

/**
 * clawt_appearance_get_lrg_accent:
 * @self: a #ClawtAppearance
 *
 * Returns: (transfer none) (nullable): clawtilla-lrg's accent as
 *   `#rrggbb`, or %NULL to take the palette's
 */
const gchar *clawt_appearance_get_lrg_accent(ClawtAppearance *self);

/**
 * clawt_appearance_set_lrg_accent:
 * @self: a #ClawtAppearance
 * @accent: (nullable): `#rgb` or `#rrggbb`; %NULL, empty or anything
 *   else clears it, so the palette's accent is used
 */
void clawt_appearance_set_lrg_accent(ClawtAppearance *self,
                                     const gchar     *accent);

/**
 * clawt_appearance_get_lrg_scale:
 * @self: a #ClawtAppearance
 *
 * Returns: clawtilla-lrg's interface scale, or 0 to follow the monitor
 */
gdouble clawt_appearance_get_lrg_scale(ClawtAppearance *self);

/**
 * clawt_appearance_set_lrg_scale:
 * @self: a #ClawtAppearance
 * @scale: a factor between %CLAWT_LRG_SCALE_MIN and %CLAWT_LRG_SCALE_MAX
 *   (clamped), or 0 or less to follow the monitor
 */
void clawt_appearance_set_lrg_scale(ClawtAppearance *self, gdouble scale);

/**
 * clawt_palette_color:
 * @css: (nullable): palette CSS in libadwaita's vocabulary
 * @name: a colour name, e.g. `window_bg_color`
 * @rgba: (out caller-allocates) (array fixed-size=4): red, green, blue
 *   and alpha, each 0..1
 *
 * Reads one `@define-color` out of a palette, following `@name`
 * references and `alpha(@name, f)`, and understanding `#rgb`, `#rgba`,
 * `#rrggbb`, `#rrggbbaa`, `rgb()` and `rgba()` (comma or space
 * separated, alpha as a fraction or a percentage).
 *
 * clawtilla-lrg draws with libregnum, which cannot read CSS, so the one
 * set of palettes all three clients share has to be read colour by
 * colour.  A colour this cannot resolve -- a function it does not know,
 * a reference loop -- is %FALSE rather than black: the caller falls back
 * to the stock value, which is what libadwaita does for a palette that
 * leaves a name out.
 *
 * Returns: %TRUE if @rgba was set
 */
gboolean clawt_palette_color(const gchar *css,
                             const gchar *name,
                             gdouble      rgba[4]);

G_END_DECLS
