/*
 * test-appearance.c - How the client looks, on this machine
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The interesting case throughout is *unset*, because "follow the
 * desktop" and "use the font the desktop currently uses" look identical
 * on screen and behave differently for ever afterwards: one keeps
 * following, the other has quietly frozen. So most of what is asserted
 * here is that a default emits nothing at all.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>

#include <math.h>
#include <string.h>

#include "clawt-test-util.h"

/*
 * Whether Pango would accept this markup.
 *
 * Checked with GMarkup rather than with Pango, because libclawt must not
 * link GTK or pango -- and Pango markup is XML once it has a single root
 * element, so a parse here catches exactly what Pango would reject: an
 * unbalanced tag, a stray "<", an unquoted attribute.  A GtkLabel handed
 * markup it cannot parse renders *nothing*, so this is the difference
 * between a wrong font and a message that silently disappears.
 */
static gboolean
markup_is_well_formed(const gchar *markup)
{
    static const GMarkupParser parser = { NULL, NULL, NULL, NULL, NULL };
    g_autoptr(GMarkupParseContext) context = NULL;
    g_autofree gchar *wrapped = g_strdup_printf("<x>%s</x>", markup);
    gboolean ok;

    context = g_markup_parse_context_new(&parser, 0, NULL, NULL);

    ok = g_markup_parse_context_parse(context, wrapped, -1, NULL) &&
         g_markup_parse_context_end_parse(context, NULL);

    return ok;
}

/*
 * A fresh appearance must produce an empty stylesheet.
 *
 * Not a tidiness point.  A rule naming the current default would freeze
 * it, so a person who later changed their desktop font would find this
 * one app ignoring it -- and would have no reason to look here, having
 * never opened the dialog.
 */
static void
test_defaults_defer_to_the_desktop(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = clawt_appearance_to_css(appearance);

    g_assert_cmpint(clawt_appearance_get_theme(appearance), ==,
                    CLAWT_THEME_SYSTEM);
    g_assert_null(clawt_appearance_get_font(appearance));
    g_assert_null(clawt_appearance_get_monospace_font(appearance));
    g_assert_cmpfloat(clawt_appearance_get_font_size(appearance), ==, 0.0);
    g_assert_cmpfloat(clawt_appearance_get_monospace_size(appearance), ==,
                      0.0);

    g_assert_cmpstr(css, ==, "");
}

static void
test_a_font_reaches_the_stylesheet(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = NULL;

    clawt_appearance_set_font(appearance, "Cantarell");
    clawt_appearance_set_font_size(appearance, 12);
    clawt_appearance_set_monospace_font(appearance, "JetBrains Mono");
    clawt_appearance_set_monospace_size(appearance, 10.5);

    css = clawt_appearance_to_css(appearance);

    g_assert_nonnull(strstr(css, "\"Cantarell\""));
    g_assert_nonnull(strstr(css, "12pt"));
    g_assert_nonnull(strstr(css, "\"JetBrains Mono\""));
    g_assert_nonnull(strstr(css, "10.5pt"));

    /* The console renders through the monospace class. */
    g_assert_nonnull(strstr(css, "monospace"));
}

/*
 * Half-set is the ordinary state -- a person who wants a bigger font at
 * the desktop's own family, or the reverse -- and each half has to be
 * independent of the other.
 */
static void
test_each_half_is_independent(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *size_only = NULL;
    g_autofree gchar *family_only = NULL;

    clawt_appearance_set_font_size(appearance, 14);
    size_only = clawt_appearance_to_css(appearance);

    g_assert_nonnull(strstr(size_only, "14pt"));
    g_assert_null(strstr(size_only, "font-family"));

    clawt_appearance_set_font_size(appearance, 0);
    clawt_appearance_set_font(appearance, "Inter");
    family_only = clawt_appearance_to_css(appearance);

    g_assert_nonnull(strstr(family_only, "font-family"));
    g_assert_null(strstr(family_only, "pt;"));
}

/*
 * A family is arbitrary text from a font chooser.  A stray quote would
 * end the CSS string early and take the rest of the stylesheet with it,
 * so it is dropped rather than escaped: no real font has one, and losing
 * a rule beats emitting a sheet GTK will refuse.
 */
static void
test_a_quote_cannot_escape_the_stylesheet(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = NULL;
    const gchar *p;
    guint quotes = 0;
    guint open_braces = 0;
    guint close_braces = 0;
    guint semicolons = 0;

    clawt_appearance_set_font(appearance,
                              "Evil\"; } * { font-size: 99pt; } x {\"");
    css = clawt_appearance_to_css(appearance);

    for (p = css; *p != '\0'; p++) {
        switch (*p) {
        case '"': quotes++; break;
        case '{': open_braces++; break;
        case '}': close_braces++; break;
        case ';': semicolons++; break;
        default: break;
        }
    }

    /*
     * Structure, not content.  "99pt" survives as text inside the quoted
     * family and is harmless there -- it names a font nobody has.  What
     * must not survive is the punctuation that would turn it into a
     * second rule: one block, one declaration, one pair of quotes.
     */
    g_assert_cmpuint(quotes, ==, 2);
    g_assert_cmpuint(open_braces, ==, 1);
    g_assert_cmpuint(close_braces, ==, 1);
    g_assert_cmpuint(semicolons, ==, 1);
}

/*
 * Reached from a file somebody may have edited by hand, which this one
 * invites -- it is five lines of YAML.  A 2 or a 2000 there would make
 * the settings dialog unreadable and therefore unable to fix itself.
 */
static void
test_an_absurd_size_is_clamped(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();

    clawt_appearance_set_font_size(appearance, 2000);
    g_assert_cmpfloat(clawt_appearance_get_font_size(appearance), <=, 48.0);

    clawt_appearance_set_font_size(appearance, 2);
    g_assert_cmpfloat(clawt_appearance_get_font_size(appearance), >=, 6.0);

    /* But 0 is "unset", not "very small", and survives. */
    clawt_appearance_set_font_size(appearance, 0);
    g_assert_cmpfloat(clawt_appearance_get_font_size(appearance), ==, 0.0);

    clawt_appearance_set_monospace_size(appearance, -5);
    g_assert_cmpfloat(clawt_appearance_get_monospace_size(appearance), ==,
                      0.0);
}

/*
 * Clearing a font must return to *unset* rather than to an empty string:
 * the second would put `font-family: ;` in the sheet, which is invalid,
 * and GTK drops the whole block it appears in -- so clearing the family
 * would silently lose the size beside it.
 */
static void
test_clearing_a_font_is_unset_not_empty(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = NULL;

    clawt_appearance_set_font(appearance, "Inter");
    clawt_appearance_set_font(appearance, "");
    g_assert_null(clawt_appearance_get_font(appearance));

    clawt_appearance_set_font(appearance, "   ");
    g_assert_null(clawt_appearance_get_font(appearance));

    clawt_appearance_set_font(appearance, NULL);
    g_assert_null(clawt_appearance_get_font(appearance));

    clawt_appearance_set_font_size(appearance, 13);
    css = clawt_appearance_to_css(appearance);

    g_assert_null(strstr(css, "font-family"));
    g_assert_nonnull(strstr(css, "13pt"));
}

static void
test_settings_survive_the_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *text = NULL;
    g_autoptr(ClawtAppearance) back = NULL;
    g_autoptr(GError) error = NULL;

    clawt_appearance_set_theme(appearance, CLAWT_THEME_DARK);
    clawt_appearance_set_font(appearance, "DejaVu Sans");
    clawt_appearance_set_font_size(appearance, 11.5);
    clawt_appearance_set_monospace_font(appearance, "Fira Code");
    clawt_appearance_set_monospace_size(appearance, 9);

    text = clawt_appearance_to_data(appearance);
    back = clawt_appearance_parse(text, &error);

    g_assert_no_error(error);
    g_assert_cmpint(clawt_appearance_get_theme(back), ==, CLAWT_THEME_DARK);
    g_assert_cmpstr(clawt_appearance_get_font(back), ==, "DejaVu Sans");
    g_assert_cmpfloat(clawt_appearance_get_font_size(back), ==, 11.5);
    g_assert_cmpstr(clawt_appearance_get_monospace_font(back), ==,
                    "Fira Code");
    g_assert_cmpfloat(clawt_appearance_get_monospace_size(back), ==, 9.0);
}

/*
 * The defaults have to round-trip too.  That is the file a person gets
 * the first time they change the theme and nothing else, and a written
 * empty font that reloaded as the string "''" would name a font nobody
 * has.
 */
static void
test_the_defaults_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *text = clawt_appearance_to_data(appearance);
    g_autoptr(ClawtAppearance) back = clawt_appearance_parse(text, NULL);
    g_autofree gchar *css = NULL;

    g_assert_nonnull(back);
    g_assert_null(clawt_appearance_get_font(back));
    g_assert_null(clawt_appearance_get_monospace_font(back));
    g_assert_cmpint(clawt_appearance_get_theme(back), ==,
                    CLAWT_THEME_SYSTEM);

    css = clawt_appearance_to_css(back);
    g_assert_cmpstr(css, ==, "");
}

/*
 * A named palette reaches the stylesheet as libadwaita's own colour
 * names, so the whole widget tree picks it up without a rule per widget.
 *
 * This is the seam the theme enum did not have: every colour came from
 * libadwaita's light/dark scheme and there was nowhere for a palette to
 * be expressed at all.
 */
static void
test_a_palette_reaches_the_stylesheet(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = NULL;

    clawt_appearance_set_theme(appearance, CLAWT_THEME_CATPPUCCIN_MOCHA);
    css = clawt_appearance_to_css(appearance);

    g_assert_nonnull(strstr(css, "@define-color window_bg_color #1e1e2e;"));
    g_assert_nonnull(strstr(css, "@define-color window_fg_color #cdd6f4;"));
    g_assert_nonnull(strstr(css, "@define-color accent_bg_color #89b4fa;"));
    g_assert_nonnull(strstr(css, "@define-color destructive_bg_color #f38ba8;"));
}

/*
 * And it reaches libadwaita's own rules, which read a different
 * namespace entirely.
 *
 * `@define-color` and the `--token` custom properties are not aliases:
 * measured on libadwaita 1.8.7, a `.accent` label under
 * `@define-color accent_color rgb(9,9,9)` stays stock blue and only
 * moves when `:root { --accent-color: ... }` says so.  A palette that
 * emits one form styles this client's own rules and leaves every
 * libadwaita-drawn accent, error, success and warning at the stock
 * GNOME colour -- blue and red icons on a Catppuccin surface.
 *
 * So both forms, for every token.  Asserted on the four that are
 * visible in the alerts panel and on one that is not, because the rule
 * is every token rather than the ones somebody happened to notice.
 */
static void
test_a_palette_speaks_both_dialects(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = NULL;

    clawt_appearance_set_theme(appearance, CLAWT_THEME_CATPPUCCIN_MOCHA);
    css = clawt_appearance_to_css(appearance);

    g_assert_nonnull(strstr(css, "--accent-color: #b4befe;"));
    g_assert_nonnull(strstr(css, "--error-color: #f38ba8;"));
    g_assert_nonnull(strstr(css, "--success-color: #a6e3a1;"));
    g_assert_nonnull(strstr(css, "--warning-color: #f9e2af;"));
    g_assert_nonnull(strstr(css, "--window-bg-color: #1e1e2e;"));

    /* The older form stays: this client's own rules read it. */
    g_assert_nonnull(strstr(css, "@define-color accent_color #b4befe;"));
}


/*
 * And the three schemes that are not palettes emit no colour at all.
 *
 * Paired with the test above deliberately: an assertion that something
 * did *not* happen passes trivially in a build where it never happens,
 * so it is only worth having next to one that proves it can.
 */
static void
test_a_scheme_that_is_not_a_palette_emits_no_colour(void)
{
    static const ClawtTheme plain[] = {
        CLAWT_THEME_SYSTEM, CLAWT_THEME_LIGHT, CLAWT_THEME_DARK
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(plain); i++) {
        g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
        g_autofree gchar *css = NULL;

        clawt_appearance_set_theme(appearance, plain[i]);
        clawt_appearance_set_font(appearance, "Inter");
        css = clawt_appearance_to_css(appearance);

        g_assert_null(strstr(css, "@define-color"));
        g_assert_nonnull(strstr(css, "font-family"));
    }
}

/*
 * A palette forces the scheme it was drawn for.  Mocha over a light
 * libadwaita is not a darker Mocha, it is libadwaita's light colours
 * fighting the palette's dark ones on every widget the palette does not
 * name.
 */
static void
test_a_palette_names_the_scheme_it_needs(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();

    g_assert_false(clawt_appearance_theme_is_dark(CLAWT_THEME_LIGHT));
    g_assert_true(clawt_appearance_theme_is_dark(CLAWT_THEME_DARK));
    g_assert_true(clawt_appearance_theme_is_dark(CLAWT_THEME_CATPPUCCIN_MOCHA));

    /* And a palette is distinguishable from a plain scheme. */
    g_assert_false(clawt_appearance_theme_has_palette(CLAWT_THEME_SYSTEM));
    g_assert_false(clawt_appearance_theme_has_palette(CLAWT_THEME_DARK));
    g_assert_true(clawt_appearance_theme_has_palette(
                      CLAWT_THEME_CATPPUCCIN_MOCHA));

    (void)appearance;
}

/* The nick is what is on disk, so it has to survive the round trip. */
static void
test_a_palette_survives_the_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *text = NULL;
    g_autoptr(ClawtAppearance) back = NULL;

    clawt_appearance_set_theme(appearance, CLAWT_THEME_CATPPUCCIN_MOCHA);
    text = clawt_appearance_to_data(appearance);

    g_assert_nonnull(strstr(text, "catppuccin-mocha"));

    back = clawt_appearance_parse(text, NULL);
    g_assert_nonnull(back);
    g_assert_cmpint(clawt_appearance_get_theme(back), ==,
                    CLAWT_THEME_CATPPUCCIN_MOCHA);
}

/*
 * A newer build may write a theme this one has never heard of, and
 * refusing the file would take the fonts down with it -- the same
 * forward-compatibility rule shadow agents exist for.
 */
static void
test_an_unknown_theme_falls_back(void)
{
    g_autoptr(ClawtAppearance) appearance =
        clawt_appearance_parse("theme: 'solarized-midnight'\n"
                               "font: 'Inter'\n", NULL);

    g_assert_nonnull(appearance);
    g_assert_cmpint(clawt_appearance_get_theme(appearance), ==,
                    CLAWT_THEME_SYSTEM);

    /* And the rest of the file still applied. */
    g_assert_cmpstr(clawt_appearance_get_font(appearance), ==, "Inter");
}

static void
test_an_empty_file_is_the_defaults(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtAppearance) empty = clawt_appearance_parse("", &error);
    g_autoptr(ClawtAppearance) comments =
        clawt_appearance_parse("# nothing\n", NULL);

    g_assert_no_error(error);
    g_assert_nonnull(empty);
    g_assert_cmpint(clawt_appearance_get_theme(empty), ==,
                    CLAWT_THEME_SYSTEM);

    g_assert_nonnull(comments);
    g_assert_null(clawt_appearance_get_font(comments));
}

static void
test_a_missing_file_is_not_an_error(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-appear-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "absent.yaml", NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtAppearance) appearance =
        clawt_appearance_load(path, &error);

    g_assert_no_error(error);
    g_assert_nonnull(appearance);
    g_assert_cmpint(clawt_appearance_get_theme(appearance), ==,
                    CLAWT_THEME_SYSTEM);

    clawt_test_remove_tree(dir);
}

static void
test_saving_and_loading_a_file(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-appear-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "sub", "look.yaml", NULL);
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autoptr(ClawtAppearance) back = NULL;
    g_autoptr(GError) error = NULL;

    clawt_appearance_set_theme(appearance, CLAWT_THEME_LIGHT);
    clawt_appearance_set_monospace_font(appearance, "Iosevka");

    g_assert_true(clawt_appearance_save(appearance, path, &error));
    g_assert_no_error(error);

    back = clawt_appearance_load(path, &error);
    g_assert_no_error(error);
    g_assert_cmpint(clawt_appearance_get_theme(back), ==, CLAWT_THEME_LIGHT);
    g_assert_cmpstr(clawt_appearance_get_monospace_font(back), ==, "Iosevka");

    /*
     * The tree.  The path here is deliberately two levels down, because
     * what is under test is that saving *creates* the directory -- so
     * unlinking the file left both the directory it made and the
     * temporary one above it, once per run for ever.
     */
    clawt_test_remove_tree(dir);
}

/*
 * Pango's <tt> is fontconfig's generic monospace alias and nothing in GTK
 * CSS redirects it, so a chosen code font reaches a chat message only if
 * the renderer names the family.  Without this, the setting worked in the
 * exec console and silently did nothing where people actually read code.
 */
static void
test_markdown_uses_the_chosen_code_font(void)
{
    g_autofree gchar *with = clawt_markdown_to_pango_full(
        "here is `code` inline", "Fira Code");
    g_autofree gchar *without =
        clawt_markdown_to_pango_full("here is `code` inline", NULL);
    g_autofree gchar *fenced =
        clawt_markdown_to_pango_full("```\\nls -la\\n```\\n", "Fira Code");

    g_assert_nonnull(strstr(with, "Fira Code"));
    g_assert_null(strstr(with, "<tt>"));

    /* Unset still uses the generic alias, which is the right default. */
    g_assert_nonnull(strstr(without, "<tt>"));
    g_assert_null(strstr(without, "font_family"));

    g_assert_nonnull(strstr(fenced, "Fira Code"));

    /* And all three are still markup Pango will accept. */
    g_assert_true(markup_is_well_formed(with));
    g_assert_true(markup_is_well_formed(without));
    g_assert_true(markup_is_well_formed(fenced));
}

/*
 * The family is the one piece of that markup which is not a literal, so
 * it is escaped -- the rule being that nothing reaches a markup parser
 * unescaped, whoever wrote it.
 */
static void
test_a_font_name_cannot_break_the_markup(void)
{
    g_autofree gchar *markup = clawt_markdown_to_pango_full(
        "`x`", "Evil\"><span foreground=\"red\">");

    g_assert_true(markup_is_well_formed(markup));
    g_assert_null(strstr(markup, "foreground=\"red\""));
}

/*
 * Every scheme the library declares is offerable by a client.
 *
 * Both clients build their control by walking this list, so a palette
 * added to clawt-appearance.c appears in each without either being
 * touched. That is the point: the GTK combo and the web select each used
 * to name the schemes themselves, and when Catppuccin Mocha was added
 * only one of the two grew a fourth entry. Nothing caught it -- a colour
 * scheme sends no IPC frame and is no slash command, so `make parity`
 * looks straight past it.
 */
static void
test_every_theme_can_be_offered(void)
{
    guint n = clawt_appearance_theme_count();
    guint i;

    g_assert_cmpuint(n, >=, 4);

    for (i = 0; i < n; i++) {
        ClawtTheme theme = clawt_appearance_theme_nth(i);
        const gchar *nick = clawt_appearance_theme_nick(theme);
        const gchar *label = clawt_appearance_theme_label(theme);

        g_assert_nonnull(nick);
        g_assert_cmpstr(nick, !=, "");
        g_assert_nonnull(label);
        g_assert_cmpstr(label, !=, "");

        /* The nick is what a cookie and a config file carry. */
        g_assert_cmpint(clawt_appearance_theme_from_nick(nick), ==, theme);
    }
}

/*
 * A nick nobody knows is the desktop's own scheme, not an error.
 *
 * The web client stores what a form posted, so this is also what keeps
 * an arbitrary string out of the cookie that ends up on data-theme.
 */
static void
test_an_unknown_theme_is_system(void)
{
    g_assert_cmpint(clawt_appearance_theme_from_nick("nonesuch"), ==,
                    CLAWT_THEME_SYSTEM);
    g_assert_cmpint(clawt_appearance_theme_from_nick(""), ==,
                    CLAWT_THEME_SYSTEM);
    g_assert_cmpint(clawt_appearance_theme_from_nick(NULL), ==,
                    CLAWT_THEME_SYSTEM);
}



/*
 * Which of black or white is legible on a configured avatar colour.
 *
 * `agents.color` is a hex string somebody types into a YAML file and
 * both clients paint an avatar with it, so both have to decide what
 * colour the initials go in -- and white on a pale yellow is
 * unreadable.  One answer, or the two would differ for exactly the
 * colours near the boundary.
 */
static void
test_which_ink_is_legible(void)
{
    /* Dark backgrounds take white. */
    g_assert_cmpstr(clawt_color_ink("#000000"), ==, "#ffffff");
    g_assert_cmpstr(clawt_color_ink("#1f6c9f"), ==, "#ffffff");
    g_assert_cmpstr(clawt_color_ink("#9f2f2d"), ==, "#ffffff");

    /* Light ones take black -- including the pale yellow that started it. */
    g_assert_cmpstr(clawt_color_ink("#ffffff"), ==, "#000000");
    g_assert_cmpstr(clawt_color_ink("#fbf3db"), ==, "#000000");
    g_assert_cmpstr(clawt_color_ink("#89b4fa"), ==, "#000000");

    /*
     * Green weighs far more than blue in the sRGB luminance the WCAG
     * contrast formula uses -- 0.7152 against 0.0722 -- so pure green
     * and pure blue land on opposite sides despite both being one
     * saturated channel.  That is the whole reason this is a function
     * rather than a look at the first digit.
     */
    g_assert_cmpstr(clawt_color_ink("#00ff00"), ==, "#000000");
    g_assert_cmpstr(clawt_color_ink("#0000ff"), ==, "#ffffff");

    /* The three-digit form is the same colour as its six-digit twin. */
    g_assert_cmpstr(clawt_color_ink("#fff"), ==, clawt_color_ink("#ffffff"));
    g_assert_cmpstr(clawt_color_ink("#000"), ==, clawt_color_ink("#000000"));
    g_assert_cmpstr(clawt_color_ink("#89f"), ==, clawt_color_ink("#8899ff"));
}

/*
 * Anything that is not one of the two forms is refused.
 *
 * This is the *only* validation `agents.color` has, and the value is
 * spliced into a stylesheet -- so a refusal here is what stops a config
 * file closing a declaration and writing rules of its own.  The caller
 * falls back to the avatar's derived colour rather than painting
 * something.
 */
static void
test_a_colour_that_is_not_one_is_refused(void)
{
    static const gchar *const rejected[] = {
        "red",                    /* a name, not a colour we parse */
        "#12345",                 /* neither three digits nor six */
        "#1234567",
        "#12",
        "#",
        "",
        "ffffff",                 /* no hash */
        "#gggggg",                /* not hex */
        "#ff00ff;color:red",      /* the injection this exists to stop */
        "#fff}body{display:none",
        NULL
    };
    gsize i;

    for (i = 0; rejected[i] != NULL; i++)
        g_assert_null(clawt_color_ink(rejected[i]));

    g_assert_null(clawt_color_ink(NULL));
}

/*
 * One agent is one colour wherever it is drawn.  The GTK sidebar's face
 * was hashed from the display name and the transcript's from the sender
 * id, so the same agent was two colours side by side.  The tone is keyed
 * on the id whenever there is one, the name only when there is not.
 */
static void
test_an_agent_is_one_colour_everywhere(void)
{
    const gchar *ids[] = { "alpha", "beta", "gamma", "delta", "epsilon",
                           "zeta", "clawtilla", NULL };
    gboolean seen[CLAWT_AVATAR_TONES] = { FALSE };
    guint distinct = 0;
    guint i;

    for (i = 0; ids[i] != NULL; i++) {
        guint tone = clawt_avatar_tone(ids[i], "Somebody");

        g_assert_cmpuint(tone, <, CLAWT_AVATAR_TONES);

        /* the sidebar (with the name) and the transcript (without) */
        g_assert_cmpuint(tone, ==, clawt_avatar_tone(ids[i], NULL));
        g_assert_cmpuint(tone, ==, clawt_avatar_tone(ids[i], "Other name"));
        g_assert_cmpstr(clawt_avatar_color(ids[i], "Alpha", NULL), ==,
                        clawt_avatar_color(ids[i], ids[i], NULL));

        if (!seen[tone]) {
            seen[tone] = TRUE;
            distinct++;
        }
    }

    /* a palette, not one colour for everybody */
    g_assert_cmpuint(distinct, >, 1);

    /*
     * And spread: unmixed djb2 modulo six put alpha, beta, delta and
     * epsilon on one tone, so a fleet named the usual way was one colour.
     */
    g_assert_cmpuint(clawt_avatar_tone("alpha", NULL), !=,
                     clawt_avatar_tone("beta", NULL));
    g_assert_cmpuint(clawt_avatar_tone("alpha", NULL), !=,
                     clawt_avatar_tone("gamma", NULL));
    g_assert_cmpuint(clawt_avatar_tone("alpha", NULL), !=,
                     clawt_avatar_tone("delta", NULL));
    g_assert_cmpuint(clawt_avatar_tone("beta", NULL), !=,
                     clawt_avatar_tone("gamma", NULL));
    g_assert_cmpuint(clawt_avatar_tone("beta", NULL), !=,
                     clawt_avatar_tone("delta", NULL));
    g_assert_cmpuint(clawt_avatar_tone("gamma", NULL), !=,
                     clawt_avatar_tone("delta", NULL));

    /* no id: the name decides, and nothing at all is still a colour */
    g_assert_cmpuint(clawt_avatar_tone(NULL, "Visitor"), ==,
                     clawt_avatar_tone("", "Visitor"));
    g_assert_cmpuint(clawt_avatar_tone(NULL, "Visitor"), ==,
                     clawt_avatar_tone("Visitor", NULL));
    g_assert_cmpuint(clawt_avatar_tone(NULL, NULL), <, CLAWT_AVATAR_TONES);
}

/*
 * A configured colour wins when it is one, and every derived tone is a
 * colour the initials can be read on -- clawt_color_ink() accepts each,
 * which is also what lets a client splice it into a stylesheet.
 */
static void
test_a_configured_colour_wins_and_every_tone_is_legible(void)
{
    guint i;

    g_assert_cmpstr(clawt_avatar_color("alpha", "Alpha", "#89b4fa"), ==,
                    "#89b4fa");

    /* not a colour: the derived one, never the text that was typed */
    g_assert_cmpstr(clawt_avatar_color("alpha", "Alpha",
                                       "#ff00ff;color:red"), ==,
                    clawt_avatar_tone_color(clawt_avatar_tone("alpha",
                                                              NULL)));
    g_assert_cmpstr(clawt_avatar_color("alpha", "Alpha", ""), ==,
                    clawt_avatar_tone_color(clawt_avatar_tone("alpha",
                                                              NULL)));

    for (i = 0; i < CLAWT_AVATAR_TONES; i++) {
        const gchar *color = clawt_avatar_tone_color(i);

        g_assert_nonnull(clawt_color_ink(color));
        g_assert_cmpstr(clawt_color_ink(color), ==, "#ffffff");
    }

    /* out of range wraps rather than reading past the table */
    g_assert_cmpstr(clawt_avatar_tone_color(CLAWT_AVATAR_TONES), ==,
                    clawt_avatar_tone_color(0));
}


/* ── The reading measurements ──────────────────────────────────────── */

/*
 * Unset emits no rule, exactly as an unset font does.
 *
 * The whole reason CLAWT_MEASURE_DEFAULT means defer rather than "90%"
 * is that a value naming the current default freezes it -- so a later
 * change to the shipped column would not reach anyone who had ever
 * opened the dialog. The two states look identical on screen and
 * diverge for ever afterwards.
 */
static void
test_unset_measurements_emit_nothing(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = clawt_appearance_to_css(appearance);

    g_assert_cmpint(clawt_appearance_get_measure_unit(appearance), ==,
                    CLAWT_MEASURE_DEFAULT);
    g_assert_cmpint(clawt_appearance_get_measure_amount(appearance), ==, 0);
    g_assert_cmpint(clawt_appearance_get_run_spacing(appearance), ==, 0);
    g_assert_null(strstr(css, "--chat-measure"));
    g_assert_null(strstr(css, "--chat-run-gap"));
}

static void
test_measurements_reach_the_stylesheet(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = NULL;

    clawt_appearance_set_measure(appearance, CLAWT_MEASURE_PIXELS, 720);
    clawt_appearance_set_run_spacing(appearance, 18);

    css = clawt_appearance_to_css(appearance);

    g_assert_nonnull(strstr(css, "--chat-measure: 720px;"));
    g_assert_nonnull(strstr(css, "--chat-run-gap: 18px;"));
}

/*
 * The unit survives all the way into the declaration.
 *
 * Resolving a percentage or a character count to pixels while writing
 * the sheet would freeze it at whatever the window happened to be, and
 * the setting would then look correct and stop tracking -- the same
 * shape as naming the current font instead of deferring to it.  A
 * character count carries the gutter with it, because a count is about
 * the words and the words start past the avatar.
 */
static void
test_the_unit_reaches_the_stylesheet(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();

    clawt_appearance_set_measure(appearance, CLAWT_MEASURE_PERCENT, 90);

    {
        g_autofree gchar *css = clawt_appearance_to_css(appearance);

        g_assert_nonnull(strstr(css, "--chat-measure: 90%;"));
    }

    clawt_appearance_set_measure(appearance, CLAWT_MEASURE_COLUMNS, 80);

    {
        g_autofree gchar *css = clawt_appearance_to_css(appearance);

        g_assert_nonnull(strstr(
            css, "--chat-measure: calc(80ch + var(--chat-gutter));"));
    }
}

/*
 * Clamped rather than refused, because this file is edited by hand and
 * a value that made the transcript unusable would leave no obvious way
 * to fix it from inside the app.
 *
 * Per unit, which is the whole point: 90 is a legitimate percentage and
 * far below the pixel floor, so one shared range would have turned the
 * shipped column into 320px the moment somebody typed it.  And the zero
 * that means defer -- a floor applied to 0 would turn "follow the
 * shipped column" into a number, which is the bug this shape is most
 * likely to grow.
 */
static void
test_measurements_are_clamped(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();

    clawt_appearance_set_measure(appearance, CLAWT_MEASURE_PIXELS, 10);
    g_assert_cmpint(clawt_appearance_get_measure_amount(appearance), ==,
                    CLAWT_APPEARANCE_MIN_MEASURE);

    clawt_appearance_set_measure(appearance, CLAWT_MEASURE_PIXELS, 99999);
    g_assert_cmpint(clawt_appearance_get_measure_amount(appearance), ==,
                    CLAWT_APPEARANCE_MAX_MEASURE);

    clawt_appearance_set_measure(appearance, CLAWT_MEASURE_PERCENT, 90);
    g_assert_cmpint(clawt_appearance_get_measure_amount(appearance), ==, 90);
    g_assert_cmpint(clawt_appearance_get_measure_unit(appearance), ==,
                    CLAWT_MEASURE_PERCENT);

    clawt_appearance_set_measure(appearance, CLAWT_MEASURE_PERCENT, 400);
    g_assert_cmpint(clawt_appearance_get_measure_amount(appearance), ==,
                    CLAWT_APPEARANCE_MAX_PERCENT);

    /* Any unit with a non-positive amount is the shipped column. */
    clawt_appearance_set_measure(appearance, CLAWT_MEASURE_COLUMNS, 0);
    g_assert_cmpint(clawt_appearance_get_measure_unit(appearance), ==,
                    CLAWT_MEASURE_DEFAULT);
    g_assert_cmpint(clawt_appearance_get_measure_amount(appearance), ==, 0);

    clawt_appearance_set_run_spacing(appearance, 99999);
    g_assert_cmpint(clawt_appearance_get_run_spacing(appearance), ==,
                    CLAWT_APPEARANCE_MAX_RUN_SPACING);

    clawt_appearance_set_run_spacing(appearance, 0);
    g_assert_cmpint(clawt_appearance_get_run_spacing(appearance), ==, 0);
}

static void
test_measurements_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autoptr(ClawtAppearance) back = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;

    clawt_appearance_set_measure(appearance, CLAWT_MEASURE_COLUMNS, 80);
    clawt_appearance_set_run_spacing(appearance, 12);

    path = g_build_filename(g_get_user_config_dir(), "round-trip.yaml", NULL);
    g_assert_true(clawt_appearance_save(appearance, path, &error));
    g_assert_no_error(error);

    back = clawt_appearance_load(path, &error);
    g_assert_no_error(error);
    g_assert_nonnull(back);

    /*
     * The unit as well as the number.  A field that saves and does not
     * load is found months later, and this one would look like the
     * column silently reverting to pixels.
     */
    g_assert_cmpint(clawt_appearance_get_measure_unit(back), ==,
                    CLAWT_MEASURE_COLUMNS);
    g_assert_cmpint(clawt_appearance_get_measure_amount(back), ==, 80);
    g_assert_cmpint(clawt_appearance_get_run_spacing(back), ==, 12);
}

/*
 * A bare number is pixels, because that is what a bare number has
 * always meant in this file.
 *
 * The alternative -- a separate `unit:` key defaulting to anything --
 * would have read an existing file's `measure: 640` as 640 of whatever
 * the new default was, so a column somebody set once would silently
 * become the whole window or the minimum.  A self-describing value
 * cannot do that.
 */
static void
test_a_bare_number_is_still_pixels(void)
{
    g_autoptr(ClawtAppearance) appearance = NULL;
    g_autoptr(GError) error = NULL;

    appearance = clawt_appearance_parse("theme: 'dark'\nmeasure: 640\n",
                                        &error);
    g_assert_no_error(error);
    g_assert_nonnull(appearance);
    g_assert_cmpint(clawt_appearance_get_measure_unit(appearance), ==,
                    CLAWT_MEASURE_PIXELS);
    g_assert_cmpint(clawt_appearance_get_measure_amount(appearance), ==, 640);
}

/* ── The units themselves ──────────────────────────────────────────── */

/*
 * One reader for the file and the cookie, so a spelling one accepts is
 * a spelling the other accepts.
 *
 * Every case here is one somebody can type, including the ones nobody
 * would drive by hand: an amount out of range, a suffix this build has
 * never heard of, and the empty string a cleared field sends.
 */
static void
test_a_measure_parses_with_its_unit(void)
{
    static const struct {
        const gchar     *text;
        gboolean         known;
        ClawtMeasureUnit unit;
        gint             amount;
    } cases[] = {
        { "90%",    TRUE,  CLAWT_MEASURE_PERCENT, 90 },
        { " 75 % ", TRUE,  CLAWT_MEASURE_PERCENT, 75 },
        { "80ch",   TRUE,  CLAWT_MEASURE_COLUMNS, 80 },
        { "80CH",   TRUE,  CLAWT_MEASURE_COLUMNS, 80 },
        { "640px",  TRUE,  CLAWT_MEASURE_PIXELS,  640 },
        { "640",    TRUE,  CLAWT_MEASURE_PIXELS,  640 },
        { "400%",   TRUE,  CLAWT_MEASURE_PERCENT,
          CLAWT_APPEARANCE_MAX_PERCENT },
        { "1%",     TRUE,  CLAWT_MEASURE_PERCENT,
          CLAWT_APPEARANCE_MIN_PERCENT },
        { "",       FALSE, CLAWT_MEASURE_DEFAULT, 0 },
        { "0",      FALSE, CLAWT_MEASURE_DEFAULT, 0 },
        { "-5px",   FALSE, CLAWT_MEASURE_DEFAULT, 0 },
        { "wide",   FALSE, CLAWT_MEASURE_DEFAULT, 0 },
        { "80em",   FALSE, CLAWT_MEASURE_DEFAULT, 0 },
        { NULL,     FALSE, CLAWT_MEASURE_DEFAULT, 0 }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        ClawtMeasureUnit unit = CLAWT_MEASURE_PIXELS;
        gint amount = -1;

        g_assert_cmpint(clawt_measure_parse(cases[i].text, &unit, &amount),
                        ==, cases[i].known);
        g_assert_cmpint(unit, ==, cases[i].unit);
        g_assert_cmpint(amount, ==, cases[i].amount);
    }
}

static void
test_a_measure_round_trips_through_its_spelling(void)
{
    guint u;

    for (u = 0; u < clawt_measure_unit_count(); u++) {
        ClawtMeasureUnit unit = clawt_measure_unit_nth(u);
        gint preset = clawt_measure_unit_preset(unit);
        g_autofree gchar *text = clawt_measure_to_string(unit, preset);
        ClawtMeasureUnit back = CLAWT_MEASURE_PIXELS;
        gint amount = -1;

        clawt_measure_parse(text, &back, &amount);

        g_assert_cmpint(back, ==, unit);
        g_assert_cmpint(amount, ==, preset);

        /* And the nick, which is what a form and a combo carry. */
        g_assert_cmpint(
            clawt_measure_unit_from_nick(clawt_measure_unit_nick(unit)),
            ==, unit);
    }
}

/*
 * The shipped column is nine tenths of what there is, and it is one
 * number rather than a pixel constant in one client and a rem in the
 * other -- which is what those two were, and they were not even the
 * same column.
 */
static void
test_the_shipped_column_is_a_share_of_the_window(void)
{
    g_assert_cmpint(
        clawt_measure_resolve_px(CLAWT_MEASURE_DEFAULT, 0, 2000, 7.0, 56),
        ==, 1800);
    g_assert_cmpint(
        clawt_measure_resolve_px(CLAWT_MEASURE_PERCENT, 50, 2000, 7.0, 56),
        ==, 1000);

    /*
     * Not capped.  A reader who asked for nine tenths of a very wide
     * display asked for exactly that, and clamping it back to a
     * typographic maximum would be a control reporting a setting it did
     * not apply.
     */
    g_assert_cmpint(
        clawt_measure_resolve_px(CLAWT_MEASURE_DEFAULT, 0, 3840, 7.0, 56),
        >, CLAWT_APPEARANCE_MAX_MEASURE);
}

/*
 * A percentage of nothing is the reference column rather than zero.
 *
 * A clamp is built before its widget has ever been allocated, so this
 * is the answer on the first frame of every window; zero there would
 * collapse the transcript visibly, and indistinguishably from the
 * setting being broken.
 */
static void
test_an_unlaid_out_window_gets_the_reference_column(void)
{
    g_assert_cmpint(
        clawt_measure_resolve_px(CLAWT_MEASURE_DEFAULT, 0, 0, 0.0, 56),
        ==, CLAWT_CHAT_CLAMP_WIDTH);
    g_assert_cmpint(
        clawt_measure_resolve_px(CLAWT_MEASURE_PERCENT, 90, 0, 0.0, 56),
        ==, CLAWT_CHAT_CLAMP_WIDTH);
}

/*
 * A character count is about the words, so the inset comes with it.
 *
 * 80 columns that included the avatar gutter would be 80 less the
 * gutter's worth of characters -- a different number at every font
 * size, and wrong in a way nobody would think to measure.
 */
static void
test_a_character_count_carries_the_inset(void)
{
    g_assert_cmpint(
        clawt_measure_resolve_px(CLAWT_MEASURE_COLUMNS, 80, 4000, 7.0, 56),
        ==, 80 * 7 + 56);

    /*
     * And it follows the font: the same count at a larger character is
     * a wider column, which is the whole reason a count is worth
     * offering beside a pixel width.
     */
    g_assert_cmpint(
        clawt_measure_resolve_px(CLAWT_MEASURE_COLUMNS, 80, 4000, 14.0, 56),
        >,
        clawt_measure_resolve_px(CLAWT_MEASURE_COLUMNS, 80, 4000, 7.0, 56));
}

/*
 * Never wider than there is, and never below the floor.
 *
 * The floor yields to the window rather than overriding it: 320px of
 * column in a 200px window is a horizontal scrollbar, which is worse
 * than a narrow column.
 */
static void
test_a_resolved_measure_fits_the_window(void)
{
    g_assert_cmpint(
        clawt_measure_resolve_px(CLAWT_MEASURE_PIXELS, 1600, 700, 7.0, 56),
        ==, 700);
    g_assert_cmpint(
        clawt_measure_resolve_px(CLAWT_MEASURE_PERCENT, 20, 800, 7.0, 56),
        ==, CLAWT_APPEARANCE_MIN_MEASURE);
    g_assert_cmpint(
        clawt_measure_resolve_px(CLAWT_MEASURE_PERCENT, 50, 200, 7.0, 56),
        ==, 200);
}

/* ── Palettes from disk ────────────────────────────────────────────── */

static void
write_palette(const gchar *nick, const gchar *contents)
{
    g_autofree gchar *dir = clawt_appearance_palette_dir();
    g_autofree gchar *name = g_strdup_printf("%s.css", nick);
    g_autofree gchar *path = NULL;

    g_mkdir_with_parents(dir, 0700);
    path = g_build_filename(dir, name, NULL);
    g_assert_true(g_file_set_contents(path, contents, -1, NULL));
    clawt_appearance_reload_palettes();
}

/*
 * A palette added without touching C is the whole point of item four:
 * before this, a colour scheme was a fourth value of an enum, so adding
 * one was a code change and a rebuild and adjusting one you mostly
 * liked was not possible at all.
 */
static void
test_a_palette_on_disk_becomes_a_scheme(void)
{
    guint before;
    guint after;
    guint i;
    gboolean found = FALSE;

    clawt_appearance_reload_palettes();
    before = clawt_appearance_scheme_count();

    write_palette("gruvbox-dark",
                  "/* clawtilla-palette: label=\"Gruvbox Dark\" dark=1 */\n"
                  "@define-color accent_color #fabd2f;\n");

    after = clawt_appearance_scheme_count();
    g_assert_cmpint(after, ==, before + 1);

    for (i = 0; i < after; i++) {
        if (g_strcmp0(clawt_appearance_scheme_nth_nick(i),
                      "gruvbox-dark") == 0) {
            found = TRUE;
            g_assert_cmpstr(clawt_appearance_scheme_nth_label(i), ==,
                            "Gruvbox Dark");
        }
    }

    g_assert_true(found);
}

/*
 * And it is selectable, round-trips through the file, and reaches the
 * stylesheet -- three separate things, and a palette that did only the
 * first would look chosen and draw nothing.
 */
static void
test_a_palette_is_selectable_and_reaches_the_sheet(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = NULL;

    write_palette("inkwell",
                  "/* clawtilla-palette: label=\"Inkwell\" dark=1 */\n"
                  "@define-color accent_color #123456;\n");

    clawt_appearance_set_scheme(appearance, "inkwell");
    g_assert_cmpstr(clawt_appearance_get_scheme(appearance), ==, "inkwell");

    /* A dark palette gets a dark base, which is what the clients are told. */
    g_assert_cmpint(clawt_appearance_get_theme(appearance), ==,
                    CLAWT_THEME_DARK);

    g_assert_nonnull(clawt_appearance_get_palette_css(appearance));

    css = clawt_appearance_to_css(appearance);
    g_assert_nonnull(strstr(css, "@define-color accent_color #123456;"));

    /*
     * And in libadwaita's dialect too, derived from the same lines --
     * a palette emitting only @define-color styles this client's own
     * rules and leaves every libadwaita-drawn accent at stock GNOME.
     */
    g_assert_nonnull(strstr(css, "--accent-color: #123456;"));
}

/*
 * A palette with no header still works: the basename is the label and
 * dark is assumed, because almost every hand-written palette is and
 * light base styling under dark colours is far worse than the reverse.
 */
static void
test_a_palette_without_a_header(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    guint i;

    write_palette("plain", "@define-color accent_color #abcdef;\n");

    clawt_appearance_set_scheme(appearance, "plain");
    g_assert_cmpstr(clawt_appearance_get_scheme(appearance), ==, "plain");
    g_assert_cmpint(clawt_appearance_get_theme(appearance), ==,
                    CLAWT_THEME_DARK);

    for (i = 0; i < clawt_appearance_scheme_count(); i++) {
        if (g_strcmp0(clawt_appearance_scheme_nth_nick(i), "plain") == 0)
            g_assert_cmpstr(clawt_appearance_scheme_nth_label(i), ==,
                            "plain");
    }
}

/*
 * A scheme this build has not got follows the system rather than
 * failing. Three ordinary ways to get here -- a deleted palette file, a
 * newer build's scheme read by an older one, and a typo -- and refusing
 * would take the fonts down with the colour.
 */
static void
test_a_missing_palette_follows_the_system(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();

    clawt_appearance_set_scheme(appearance, "never-existed");

    g_assert_cmpstr(clawt_appearance_get_scheme(appearance), ==, "system");
    g_assert_null(clawt_appearance_get_palette_css(appearance));
}

/*
 * A built-in scheme is not a file palette, so it emits no separate
 * sheet -- the web client would otherwise define the same colours
 * twice.
 */
static void
test_a_builtin_has_no_palette_sheet(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();

    clawt_appearance_set_scheme(appearance, "catppuccin-mocha");
    g_assert_cmpstr(clawt_appearance_get_scheme(appearance), ==,
                    "catppuccin-mocha");
    g_assert_null(clawt_appearance_get_palette_css(appearance));
}

/*
 * Every built-in palette names every colour libadwaita reads.
 *
 * The comment above the Catppuccin table claimed this for as long as the
 * table had been there, and it was wrong by fourteen colours -- which is
 * the whole reason clawt_appearance_palette_missing() exists.  A palette
 * that omits one is not broken and does not warn: it silently keeps
 * stock GNOME's value for that colour, so the symptom is one widget in
 * the wrong grey in a window that is otherwise perfect.  The alerts
 * panel was drawn from `--secondary-sidebar-bg-color` for the whole life
 * of the feature, and nothing anywhere could have said so.
 *
 * The failure message names the colours, because "the palette is
 * incomplete" sends somebody to read fifty lines of hex.
 */
static void
test_every_builtin_palette_is_complete(void)
{
    guint i;

    for (i = 0; i < clawt_appearance_theme_count(); i++) {
        ClawtTheme theme = clawt_appearance_theme_nth(i);
        g_autoptr(ClawtAppearance) appearance = NULL;
        g_autofree gchar *css = NULL;
        g_auto(GStrv) missing = NULL;

        if (!clawt_appearance_theme_has_palette(theme))
            continue;

        appearance = clawt_appearance_new();
        clawt_appearance_set_theme(appearance, theme);
        css = clawt_appearance_to_css(appearance);
        missing = clawt_appearance_palette_missing(css);

        if (missing[0] != NULL) {
            g_autofree gchar *joined = g_strjoinv(", ", missing);

            g_error("palette '%s' does not define: %s",
                    clawt_appearance_theme_nick(theme), joined);
        }
    }
}

/*
 * And the check fails when a colour is absent.
 *
 * A completeness check that has never been shown to fire is a check that
 * reports complete for every palette, including the empty one.  This
 * asserts on the *name* rather than on a count, so a colour removed from
 * required_colors[] cannot make it pass.
 */
static void
test_an_incomplete_palette_is_reported(void)
{
    static const gchar partial[] =
        "@define-color window_bg_color #1e1e2e;\n"
        "@define-color window_fg_color #cdd6f4;\n";
    g_auto(GStrv) missing = clawt_appearance_palette_missing(partial);
    g_auto(GStrv) nothing = clawt_appearance_palette_missing("");
    gboolean found_secondary = FALSE;
    gboolean found_window = FALSE;
    guint i;

    for (i = 0; missing[i] != NULL; i++) {
        if (g_strcmp0(missing[i], "secondary_sidebar_bg_color") == 0)
            found_secondary = TRUE;

        if (g_strcmp0(missing[i], "window_bg_color") == 0)
            found_window = TRUE;
    }

    g_assert_true(found_secondary);
    g_assert_false(found_window);

    /* An empty palette is every colour, not zero of them. */
    g_assert_cmpuint(g_strv_length(nothing), ==, g_strv_length(missing) + 2);
}

/*
 * A palette written in custom properties is complete too.
 *
 * Both spellings are the same statement -- this file emits
 * `@define-color` and derives the rest, while a palette copied off the
 * web is as likely to be `--window-bg-color`.  Reporting the second kind
 * as incomplete would be a warning about a file that works perfectly.
 */
static void
test_a_palette_may_be_written_in_either_dialect(void)
{
    static const gchar dashed[] = ":root { --window-bg-color: #1e1e2e; }";
    g_auto(GStrv) missing = clawt_appearance_palette_missing(dashed);
    guint i;

    for (i = 0; missing[i] != NULL; i++)
        g_assert_cmpstr(missing[i], !=, "window_bg_color");
}

/*
 * `shade_color` is not found inside `card_shade_color`.
 *
 * The obvious implementation is a substring search, and a substring
 * search reports a palette defining only `card_shade_color` as also
 * defining `shade_color`, `headerbar_shade_color` and every other name
 * ending the same way.  That direction of wrongness is the dangerous
 * one: the check passes and the palette is still incomplete.
 */
static void
test_one_colour_is_not_found_inside_another(void)
{
    static const gchar suffixed[] =
        "@define-color card_shade_color #11111b;\n";
    g_auto(GStrv) missing = clawt_appearance_palette_missing(suffixed);
    gboolean found_shade = FALSE;
    gboolean found_card = FALSE;
    guint i;

    for (i = 0; missing[i] != NULL; i++) {
        if (g_strcmp0(missing[i], "shade_color") == 0)
            found_shade = TRUE;

        if (g_strcmp0(missing[i], "card_shade_color") == 0)
            found_card = TRUE;
    }

    g_assert_true(found_shade);
    g_assert_false(found_card);
}

/*
 * The two colours the alerts panel is drawn from, by name.
 *
 * Named rather than left to the completeness test because these are the
 * two that were reported, and a regression in either is a visible one:
 * a panel in stock GNOME's grey, and a checked toggle in literal white.
 * `--active-toggle-bg-color` is the sharper of the two -- libadwaita has
 * no `@define-color` behind it, so it is reachable only as a custom
 * property, and a palette that emitted the `@define-color` form alone
 * would leave the toggle white while looking complete.
 */
static void
test_the_alerts_panel_colours_reach_the_stylesheet(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = NULL;

    clawt_appearance_set_theme(appearance, CLAWT_THEME_CATPPUCCIN_MOCHA);
    css = clawt_appearance_to_css(appearance);

    g_assert_nonnull(strstr(css, "--secondary-sidebar-bg-color:"));
    g_assert_nonnull(strstr(css, "--active-toggle-bg-color:"));
    g_assert_nonnull(strstr(css, "--active-toggle-fg-color:"));

    /* Not white, which is what libadwaita would have used. */
    g_assert_null(strstr(css, "--active-toggle-bg-color: #ffffff"));
}

/*
 * Every foreground this palette names clears WCAG AA on the ground it
 * is named against.
 *
 * The web client's sheet grew this check first, and found one token
 * under the line that nobody had ever measured.  The palette here is
 * the same colours in the other vocabulary, so it is worth the same
 * question -- and it is answerable without a window, because a
 * `<name>_fg_color` and its `<name>_bg_color` are a pair by
 * libadwaita's own convention.
 *
 * What this cannot check is stock GNOME: those colours are
 * libadwaita's and are not in this tree.  A check finds the layer it
 * looks at, and this one looks at the palettes clawtilla ships.
 */
static gdouble
srgb_channel(gint byte)
{
    gdouble v = byte / 255.0;

    return v <= 0.03928 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static gdouble
hex_luminance(const gchar *hex)
{
    gchar pair[3] = { 0, 0, 0 };
    gdouble channels[3];
    gsize i;

    for (i = 0; i < 3; i++) {
        pair[0] = hex[1 + i * 2];
        pair[1] = hex[2 + i * 2];
        channels[i] = srgb_channel((gint)g_ascii_strtoull(pair, NULL, 16));
    }

    return 0.2126 * channels[0] + 0.7152 * channels[1] + 0.0722 * channels[2];
}

/* The hex a named colour is defined as, or NULL. */
static gchar *
defined_color(const gchar *css, const gchar *name)
{
    g_autofree gchar *needle = g_strdup_printf("@define-color %s #", name);
    const gchar *at = strstr(css, needle);

    if (at == NULL)
        return NULL;

    return g_strndup(at + strlen(needle) - 1, 7);
}

static void
test_the_palette_clears_aa(void)
{
    static const gchar *pairs[] = {
        "window", "view", "headerbar", "sidebar", "secondary_sidebar",
        "card", "dialog", "popover", "thumbnail", "active_toggle",
        "overview", "accent", "destructive", "error", "success", "warning",
        NULL
    };
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = NULL;
    gsize i;
    guint checked = 0;

    clawt_appearance_set_theme(appearance, CLAWT_THEME_CATPPUCCIN_MOCHA);
    css = clawt_appearance_to_css(appearance);

    for (i = 0; pairs[i] != NULL; i++) {
        g_autofree gchar *fg_name = g_strdup_printf("%s_fg_color", pairs[i]);
        g_autofree gchar *bg_name = g_strdup_printf("%s_bg_color", pairs[i]);
        g_autofree gchar *fg = defined_color(css, fg_name);
        g_autofree gchar *bg = defined_color(css, bg_name);
        gdouble a;
        gdouble b;
        gdouble ratio;

        /*
         * A name the palette does not define is a row to remove from
         * this list, not a silent skip -- the list is the declaration
         * of what is being checked.
         */
        g_assert_nonnull(fg);
        g_assert_nonnull(bg);

        a = hex_luminance(fg);
        b = hex_luminance(bg);
        ratio = (MAX(a, b) + 0.05) / (MIN(a, b) + 0.05);

        if (ratio < 4.5)
            g_error("%s (%s) on %s (%s) is %.2f:1, under AA's 4.5 for text",
                    fg_name, fg, bg_name, bg, ratio);

        checked++;
    }

    /* And the list was not silently empty. */
    g_assert_cmpuint(checked, ==, G_N_ELEMENTS(pairs) - 1);
}

/* ── Descriptions in the agent list ────────────────────────────── */

/*
 * The one field here whose zero does not mean "defer".
 *
 * A boolean has no third state to spend on deferring, so the choice is
 * which of the two costs nothing -- and it has to be the behaviour the
 * clients already had, or an appearance nobody has touched would start
 * hiding text that has been on screen since the sidebar was written.
 * Asserted on a *fresh* appearance rather than on a parsed one, because
 * g_new0() is what actually decides this.
 */
static void
test_descriptions_are_shown_by_default(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();

    g_assert_true(clawt_appearance_get_show_descriptions(appearance));
}

static void
test_descriptions_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *off = NULL;
    g_autofree gchar *on = NULL;
    g_autoptr(ClawtAppearance) back_off = NULL;
    g_autoptr(ClawtAppearance) back_on = NULL;
    g_autoptr(ClawtAppearance) copy = NULL;

    clawt_appearance_set_show_descriptions(appearance, FALSE);
    g_assert_false(clawt_appearance_get_show_descriptions(appearance));

    /*
     * Through the file, not only through the setter.  The setting is
     * written by one client and read by the next process to start, so
     * a serialiser that never learned about the field would look
     * perfect in memory and lose the choice on every restart.
     */
    off = clawt_appearance_to_data(appearance);
    back_off = clawt_appearance_parse(off, NULL);
    g_assert_nonnull(back_off);
    g_assert_false(clawt_appearance_get_show_descriptions(back_off));

    clawt_appearance_set_show_descriptions(appearance, TRUE);
    on = clawt_appearance_to_data(appearance);
    back_on = clawt_appearance_parse(on, NULL);
    g_assert_nonnull(back_on);
    g_assert_true(clawt_appearance_get_show_descriptions(back_on));

    /*
     * And the copy carries it.  clawt_appearance_copy() is a
     * field-by-field list, so a field added to the struct and not to
     * that list is silently dropped the moment the preferences dialog
     * copies the appearance to edit it -- which looks like the switch
     * not sticking.
     */
    clawt_appearance_set_show_descriptions(appearance, FALSE);
    copy = clawt_appearance_copy(appearance);
    g_assert_false(clawt_appearance_get_show_descriptions(copy));
}

/*
 * The sidebar's hidden state survives the file and the copy, defaults to
 * shown, and reads as hidden only for a recognisable "on": a typo that
 * hid the fleet would look like the fleet had gone.
 */
static void
test_sidebar_collapsed_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autoptr(ClawtAppearance) back = NULL;
    g_autoptr(ClawtAppearance) copy = NULL;
    g_autoptr(ClawtAppearance) typo = NULL;
    g_autoptr(ClawtAppearance) absent = NULL;
    g_autofree gchar *data = NULL;

    g_assert_false(clawt_appearance_get_sidebar_collapsed(appearance));

    clawt_appearance_set_sidebar_collapsed(appearance, TRUE);
    data = clawt_appearance_to_data(appearance);
    g_assert_nonnull(strstr(data, "sidebar_collapsed: true"));
    back = clawt_appearance_parse(data, NULL);
    g_assert_nonnull(back);
    g_assert_true(clawt_appearance_get_sidebar_collapsed(back));

    copy = clawt_appearance_copy(appearance);
    g_assert_true(clawt_appearance_get_sidebar_collapsed(copy));

    typo = clawt_appearance_parse("sidebar_collapsed: ture\n", NULL);
    g_assert_nonnull(typo);
    g_assert_false(clawt_appearance_get_sidebar_collapsed(typo));

    absent = clawt_appearance_parse("theme: catppuccin-mocha\n", NULL);
    g_assert_nonnull(absent);
    g_assert_false(clawt_appearance_get_sidebar_collapsed(absent));
}

/*
 * The sidebar's width survives the file, the copy and a merge, defaults
 * to 0 (each client's own width, not a pixel count), and a hand-edited
 * extreme is clamped rather than honoured.  A typo reads as the default:
 * `wide` must not become a width, and it must not refuse to start.
 */
static void
test_sidebar_width_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autoptr(ClawtAppearance) back = NULL;
    g_autoptr(ClawtAppearance) copy = NULL;
    g_autoptr(ClawtAppearance) typo = NULL;
    g_autoptr(ClawtAppearance) absent = NULL;
    g_autoptr(ClawtAppearance) low = NULL;
    g_autoptr(ClawtAppearance) high = NULL;
    g_autoptr(ClawtAppearance) negative = NULL;
    g_autoptr(ClawtAppearance) base = NULL;
    g_autoptr(ClawtAppearance) baseline = NULL;
    g_autoptr(ClawtAppearance) edited = NULL;
    g_autofree gchar *fresh = NULL;
    g_autofree gchar *data = NULL;

    g_assert_cmpint(clawt_appearance_get_sidebar_width(appearance), ==, 0);
    fresh = clawt_appearance_to_data(appearance);
    g_assert_nonnull(strstr(fresh, "sidebar_width: 0"));

    clawt_appearance_set_sidebar_width(appearance, 320);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(appearance), ==, 320);
    data = clawt_appearance_to_data(appearance);
    g_assert_nonnull(strstr(data, "sidebar_width: 320"));
    back = clawt_appearance_parse(data, NULL);
    g_assert_nonnull(back);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(back), ==, 320);

    copy = clawt_appearance_copy(appearance);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(copy), ==, 320);

    /*
     * The preferences dialog copies a baseline and merges the edit.
     * A field missing from that merge is dropped the moment the dialog
     * opens, which looks like the width not sticking.
     */
    base = clawt_appearance_new();
    baseline = clawt_appearance_new();
    edited = clawt_appearance_new();
    clawt_appearance_set_sidebar_width(edited, 320);
    clawt_appearance_merge_edits(base, baseline, edited);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(base), ==, 320);

    clawt_appearance_set_sidebar_width(appearance, 2);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(appearance), ==,
                    CLAWT_APPEARANCE_MIN_SIDEBAR_WIDTH);
    clawt_appearance_set_sidebar_width(appearance, 9000);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(appearance), ==,
                    CLAWT_APPEARANCE_MAX_SIDEBAR_WIDTH);
    clawt_appearance_set_sidebar_width(appearance, -4);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(appearance), ==, 0);

    low = clawt_appearance_parse("sidebar_width: 2\n", NULL);
    g_assert_nonnull(low);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(low), ==,
                    CLAWT_APPEARANCE_MIN_SIDEBAR_WIDTH);

    high = clawt_appearance_parse("sidebar_width: 9000\n", NULL);
    g_assert_nonnull(high);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(high), ==,
                    CLAWT_APPEARANCE_MAX_SIDEBAR_WIDTH);

    negative = clawt_appearance_parse("sidebar_width: -4\n", NULL);
    g_assert_nonnull(negative);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(negative), ==, 0);

    typo = clawt_appearance_parse("sidebar_width: nope\n", NULL);
    g_assert_nonnull(typo);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(typo), ==, 0);

    absent = clawt_appearance_parse("theme: catppuccin-mocha\n", NULL);
    g_assert_nonnull(absent);
    g_assert_cmpint(clawt_appearance_get_sidebar_width(absent), ==, 0);

    /* 0 is the sentinel, not a width to fit. */
    g_assert_cmpint(clawt_appearance_fit_sidebar_width(0, 2000), ==, 0);
    /* Unknown window: clamp, and do not invent a content floor. */
    g_assert_cmpint(clawt_appearance_fit_sidebar_width(500, 0), ==, 500);
    g_assert_cmpint(clawt_appearance_fit_sidebar_width(50, 2000), ==,
                    CLAWT_APPEARANCE_MIN_SIDEBAR_WIDTH);
    g_assert_cmpint(clawt_appearance_fit_sidebar_width(9000, 2000), ==,
                    CLAWT_APPEARANCE_MAX_SIDEBAR_WIDTH);
    /* 800 leaves 400 for the page, which is the floor. */
    g_assert_cmpint(clawt_appearance_fit_sidebar_width(500, 800), ==, 400);
    g_assert_cmpint(clawt_appearance_fit_sidebar_width(500, 2000), ==, 500);
    /* Too narrow for both floors: the sidebar keeps its own. */
    g_assert_cmpint(clawt_appearance_fit_sidebar_width(500, 500), ==,
                    CLAWT_APPEARANCE_MIN_SIDEBAR_WIDTH);
}

/*
 * Faces move by default, survive the file and the copy when turned off,
 * and only a recognisable "off" stops them: a typo that froze every face
 * would look like the faces were broken.
 */
static void
test_animate_faces_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autoptr(ClawtAppearance) back = NULL;
    g_autoptr(ClawtAppearance) copy = NULL;
    g_autoptr(ClawtAppearance) typo = NULL;
    g_autoptr(ClawtAppearance) absent = NULL;
    g_autofree gchar *data = NULL;
    g_autofree gchar *fresh = clawt_appearance_to_data(appearance);

    g_assert_true(clawt_appearance_get_animate_faces(appearance));
    g_assert_nonnull(strstr(fresh, "animate_faces: true"));

    clawt_appearance_set_animate_faces(appearance, FALSE);
    data = clawt_appearance_to_data(appearance);
    g_assert_nonnull(strstr(data, "animate_faces: false"));
    back = clawt_appearance_parse(data, NULL);
    g_assert_nonnull(back);
    g_assert_false(clawt_appearance_get_animate_faces(back));

    copy = clawt_appearance_copy(appearance);
    g_assert_false(clawt_appearance_get_animate_faces(copy));

    typo = clawt_appearance_parse("animate_faces: flase\n", NULL);
    g_assert_nonnull(typo);
    g_assert_true(clawt_appearance_get_animate_faces(typo));

    absent = clawt_appearance_parse("theme: catppuccin-mocha\n", NULL);
    g_assert_nonnull(absent);
    g_assert_true(clawt_appearance_get_animate_faces(absent));
}

/*
 * A file written before this key existed keeps its descriptions.
 *
 * Absent has to be "show" rather than "off", or upgrading would empty
 * every row in the sidebar for everybody who had ever opened the
 * Appearance page -- with nothing on screen to say why, since the
 * setting would read as correct.
 */
static void
test_an_absent_key_shows_descriptions(void)
{
    g_autoptr(ClawtAppearance) appearance =
        clawt_appearance_parse("theme: 'dark'\nrun_spacing: 18\n", NULL);

    g_assert_nonnull(appearance);
    g_assert_true(clawt_appearance_get_show_descriptions(appearance));
}

/*
 * ...and so does a value nobody can read.
 *
 * This file is edited by hand.  Refusing to draw the descriptions
 * because somebody typed `yse` would look exactly like the setting
 * working, which is the worst of the three possible answers.
 */
static void
test_an_unreadable_value_shows_descriptions(void)
{
    g_autoptr(ClawtAppearance) typo =
        clawt_appearance_parse("agent_descriptions: 'yse'\n", NULL);
    g_autoptr(ClawtAppearance) off =
        clawt_appearance_parse("agent_descriptions: 'no'\n", NULL);

    g_assert_nonnull(typo);
    g_assert_true(clawt_appearance_get_show_descriptions(typo));

    /* The spellings that are honoured are honoured. */
    g_assert_nonnull(off);
    g_assert_false(clawt_appearance_get_show_descriptions(off));
}

/*
 * It reaches no stylesheet.
 *
 * Both clients act on this by drawing a row differently, not by
 * emitting a rule -- the GTK sidebar moves the text to a tooltip and
 * the web one moves it to a `title`.  A CSS declaration here would be a
 * second implementation, and the one that hid the text with
 * `display:none` would leave it in the page for anything that reads the
 * page rather than looks at it.
 */
static void
test_descriptions_emit_no_css(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autofree gchar *css = NULL;

    clawt_appearance_set_show_descriptions(appearance, FALSE);
    css = clawt_appearance_to_css(appearance);

    g_assert_null(strstr(css, "agent-desc"));
    g_assert_null(strstr(css, "description"));
}

/* ── clawtilla-lrg's own keys ─────────────────────────────────────── */

static void
test_lrg_keys_default_to_zero(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();

    /* zero is the shipped value, so an old file keeps its behaviour */
    g_assert_cmpint(clawt_appearance_get_lrg_motion(appearance), ==,
                    CLAWT_LRG_MOTION_DEFAULT);
    g_assert_cmpint(clawt_appearance_get_lrg_material(appearance), ==,
                    CLAWT_LRG_MATERIAL_DEFAULT);
    g_assert_cmpint(clawt_appearance_get_lrg_background(appearance), ==,
                    CLAWT_LRG_BACKGROUND_DEFAULT);
    g_assert_null(clawt_appearance_get_lrg_accent(appearance));
    g_assert_cmpfloat(clawt_appearance_get_lrg_scale(appearance), ==, 0.0);
}

static void
test_lrg_keys_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autoptr(ClawtAppearance) again = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *data = NULL;

    clawt_appearance_set_lrg_motion(appearance, CLAWT_LRG_MOTION_WOBBLY);
    clawt_appearance_set_lrg_material(appearance, CLAWT_LRG_MATERIAL_GLASS);
    clawt_appearance_set_lrg_background(appearance,
                                        CLAWT_LRG_BACKGROUND_PLASMA);
    clawt_appearance_set_lrg_accent(appearance, "#F0A");
    clawt_appearance_set_lrg_scale(appearance, 1.25);

    data = clawt_appearance_to_data(appearance);
    again = clawt_appearance_parse(data, &error);
    g_assert_no_error(error);

    g_assert_cmpint(clawt_appearance_get_lrg_motion(again), ==,
                    CLAWT_LRG_MOTION_WOBBLY);
    g_assert_cmpint(clawt_appearance_get_lrg_material(again), ==,
                    CLAWT_LRG_MATERIAL_GLASS);
    g_assert_cmpint(clawt_appearance_get_lrg_background(again), ==,
                    CLAWT_LRG_BACKGROUND_PLASMA);

    /* short hex is widened and lower-cased: one spelling for one colour */
    g_assert_cmpstr(clawt_appearance_get_lrg_accent(again), ==, "#ff00aa");
    g_assert_cmpfloat_with_epsilon(clawt_appearance_get_lrg_scale(again),
                                   1.25, 1e-9);

    /* and a copy carries them too */
    {
        g_autoptr(ClawtAppearance) copy = clawt_appearance_copy(again);

        g_assert_cmpstr(clawt_appearance_get_lrg_accent(copy), ==,
                        "#ff00aa");
        g_assert_cmpint(clawt_appearance_get_lrg_material(copy), ==,
                        CLAWT_LRG_MATERIAL_GLASS);
    }
}

static gboolean
count_warning(const gchar *domain, GLogLevelFlags level, const gchar *message,
              gpointer user_data)
{
    guint *count = user_data;

    (*count)++;
    return FALSE;
}

/*
 * The Office page's 2D/3D and zoom: 2D at Fit by default (what the page
 * drew before either was remembered), through the file and the copy,
 * and an unknown spelling is the default, said -- never a neighbour.
 */
static void
test_office_view_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autoptr(ClawtAppearance) back = NULL;
    g_autoptr(ClawtAppearance) copy = NULL;
    g_autoptr(ClawtAppearance) typo = NULL;
    g_autoptr(ClawtAppearance) shouted = NULL;
    g_autoptr(ClawtAppearance) pixel = NULL;
    g_autofree gchar *pixel_data = NULL;
    g_autofree gchar *fresh = NULL;
    g_autofree gchar *data = NULL;

    g_assert_cmpint(clawt_appearance_get_office_mode(appearance), ==, CLAWT_OFFICE_VIEW_2D);
    g_assert_cmpint(clawt_appearance_get_office_zoom(appearance), ==, CLAWT_OFFICE_ZOOM_FIT);
    fresh = clawt_appearance_to_data(appearance);
    g_assert_nonnull(strstr(fresh, "office_view: 2d\n"));
    g_assert_nonnull(strstr(fresh, "office_zoom: fit\n"));

    clawt_appearance_set_office_mode(appearance, CLAWT_OFFICE_VIEW_3D);
    clawt_appearance_set_office_zoom(appearance, CLAWT_OFFICE_ZOOM_2X);
    data = clawt_appearance_to_data(appearance);
    g_assert_nonnull(strstr(data, "office_view: 3d\n"));
    g_assert_nonnull(strstr(data, "office_zoom: 2x\n"));
    back = clawt_appearance_parse(data, NULL);
    g_assert_nonnull(back);
    g_assert_cmpint(clawt_appearance_get_office_mode(back), ==, CLAWT_OFFICE_VIEW_3D);
    g_assert_cmpint(clawt_appearance_get_office_zoom(back), ==, CLAWT_OFFICE_ZOOM_2X);

    copy = clawt_appearance_copy(appearance);
    g_assert_cmpint(clawt_appearance_get_office_mode(copy), ==, CLAWT_OFFICE_VIEW_3D);
    g_assert_cmpint(clawt_appearance_get_office_zoom(copy), ==, CLAWT_OFFICE_ZOOM_2X);

    /* the nicks are read in any case, as a hand-edited file spells them */
    shouted = clawt_appearance_parse("office_view: 3D\noffice_zoom: 1X\n", NULL);
    g_assert_nonnull(shouted);
    g_assert_cmpint(clawt_appearance_get_office_mode(shouted), ==, CLAWT_OFFICE_VIEW_3D);
    g_assert_cmpint(clawt_appearance_get_office_zoom(shouted), ==, CLAWT_OFFICE_ZOOM_1X);

    /* pixel-perfect is the button's words; the file stores pixel */
    pixel = clawt_appearance_parse("office_zoom: pixel-perfect\n", NULL);
    g_assert_nonnull(pixel);
    g_assert_cmpint(clawt_appearance_get_office_zoom(pixel), ==, CLAWT_OFFICE_ZOOM_PIXEL);
    pixel_data = clawt_appearance_to_data(pixel);
    g_assert_nonnull(strstr(pixel_data, "office_zoom: pixel\n"));

    /* a value out of the enum is clamped by the setter, not stored */
    clawt_appearance_set_office_zoom(appearance, (ClawtOfficeZoom)7);
    g_assert_cmpint(clawt_appearance_get_office_zoom(appearance), ==, CLAWT_OFFICE_ZOOM_FIT);

    /* said, both of them: a typo that silently did nothing would look like the setting working */
    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING, "*office_view '4d'*");
    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING, "*office_zoom '3x'*");
    typo = clawt_appearance_parse("office_view: 4d\noffice_zoom: 3x\n", NULL);
    g_test_assert_expected_messages();

    g_assert_nonnull(typo);
    g_assert_cmpint(clawt_appearance_get_office_mode(typo), ==, CLAWT_OFFICE_VIEW_2D);
    g_assert_cmpint(clawt_appearance_get_office_zoom(typo), ==, CLAWT_OFFICE_ZOOM_FIT);
}

/*
 * Where the usage board goes: on the wall by default (where the office
 * drew it before it could be moved), through the file and the copy, and
 * an unknown spelling is the default, said.
 */
static void
test_office_usage_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autoptr(ClawtAppearance) back = NULL;
    g_autoptr(ClawtAppearance) copy = NULL;
    g_autoptr(ClawtAppearance) typo = NULL;
    g_autofree gchar *fresh = NULL;
    g_autofree gchar *data = NULL;

    g_assert_cmpint(clawt_appearance_get_office_usage(appearance), ==,
                    CLAWT_OFFICE_USAGE_WORLD);
    fresh = clawt_appearance_to_data(appearance);
    g_assert_nonnull(strstr(fresh, "office_usage: world\n"));

    clawt_appearance_set_office_usage(appearance, CLAWT_OFFICE_USAGE_CORNER);
    data = clawt_appearance_to_data(appearance);
    g_assert_nonnull(strstr(data, "office_usage: corner\n"));
    back = clawt_appearance_parse(data, NULL);
    g_assert_nonnull(back);
    g_assert_cmpint(clawt_appearance_get_office_usage(back), ==, CLAWT_OFFICE_USAGE_CORNER);
    copy = clawt_appearance_copy(appearance);
    g_assert_cmpint(clawt_appearance_get_office_usage(copy), ==, CLAWT_OFFICE_USAGE_CORNER);

    clawt_appearance_set_office_usage(appearance, (ClawtOfficeUsagePlacement)9);
    g_assert_cmpint(clawt_appearance_get_office_usage(appearance), ==,
                    CLAWT_OFFICE_USAGE_WORLD);

    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING, "*office_usage 'ceiling'*");
    typo = clawt_appearance_parse("office_usage: ceiling\n", NULL);
    g_test_assert_expected_messages();
    g_assert_nonnull(typo);
    g_assert_cmpint(clawt_appearance_get_office_usage(typo), ==, CLAWT_OFFICE_USAGE_WORLD);
}

static void
test_lrg_unknown_nick_is_the_default(void)
{
    g_autoptr(ClawtAppearance) appearance = NULL;
    GLogLevelFlags fatal;
    guint warned = 0;

    /*
     * A nick this build does not know must become the default -- never a
     * neighbouring value -- and say so.  g_test_init() makes warnings
     * fatal, so they are counted by a handler and the fatal mask is
     * restored after.
     */
    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    g_test_log_set_fatal_handler(count_warning, &warned);

    appearance = clawt_appearance_parse(
        "lrg_motion: jiggly\nlrg_material: velvet\nlrg_background: lava\n",
        NULL);

    g_test_log_set_fatal_handler(NULL, NULL);
    g_log_set_always_fatal(fatal);

    g_assert_nonnull(appearance);
    g_assert_cmpint(clawt_appearance_get_lrg_motion(appearance), ==,
                    CLAWT_LRG_MOTION_DEFAULT);
    g_assert_cmpint(clawt_appearance_get_lrg_material(appearance), ==,
                    CLAWT_LRG_MATERIAL_DEFAULT);
    g_assert_cmpint(clawt_appearance_get_lrg_background(appearance), ==,
                    CLAWT_LRG_BACKGROUND_DEFAULT);
}

static void
test_lrg_out_of_range_values_are_clamped_or_dropped(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();

    clawt_appearance_set_lrg_scale(appearance, 99.0);
    g_assert_cmpfloat(clawt_appearance_get_lrg_scale(appearance), ==,
                      CLAWT_LRG_SCALE_MAX);

    clawt_appearance_set_lrg_scale(appearance, 0.1);
    g_assert_cmpfloat(clawt_appearance_get_lrg_scale(appearance), ==,
                      CLAWT_LRG_SCALE_MIN);

    clawt_appearance_set_lrg_scale(appearance, -1.0);
    g_assert_cmpfloat(clawt_appearance_get_lrg_scale(appearance), ==, 0.0);

    /* an accent that is not a colour is no accent, not a broken one */
    clawt_appearance_set_lrg_accent(appearance, "#12345");
    g_assert_null(clawt_appearance_get_lrg_accent(appearance));
    clawt_appearance_set_lrg_accent(appearance, "red");
    g_assert_null(clawt_appearance_get_lrg_accent(appearance));

    /* a value the enum does not have is the default, not a neighbour */
    clawt_appearance_set_lrg_motion(appearance, (ClawtLrgMotion)77);
    g_assert_cmpint(clawt_appearance_get_lrg_motion(appearance), ==,
                    CLAWT_LRG_MOTION_DEFAULT);
}

static void
test_lrg_enumerations_walk_and_round_trip(void)
{
    guint i;

    /* every value's nick reads back as that value, and has a label */
    for (i = 0; i < clawt_lrg_motion_count(); i++) {
        ClawtLrgMotion value = clawt_lrg_motion_nth(i);
        ClawtLrgMotion back = CLAWT_LRG_MOTION_DEFAULT;

        g_assert_true(clawt_lrg_motion_from_nick(
            clawt_lrg_motion_nick(value), &back));
        g_assert_cmpint(back, ==, value);
        g_assert_cmpstr(clawt_lrg_motion_label(value), !=, "");
    }

    for (i = 0; i < clawt_lrg_material_count(); i++) {
        ClawtLrgMaterial value = clawt_lrg_material_nth(i);
        ClawtLrgMaterial back = CLAWT_LRG_MATERIAL_DEFAULT;

        g_assert_true(clawt_lrg_material_from_nick(
            clawt_lrg_material_nick(value), &back));
        g_assert_cmpint(back, ==, value);
    }

    for (i = 0; i < clawt_lrg_background_count(); i++) {
        ClawtLrgBackground value = clawt_lrg_background_nth(i);
        ClawtLrgBackground back = CLAWT_LRG_BACKGROUND_DEFAULT;

        g_assert_true(clawt_lrg_background_from_nick(
            clawt_lrg_background_nick(value), &back));
        g_assert_cmpint(back, ==, value);
    }

    g_assert_cmpuint(clawt_lrg_motion_count(), ==, 6);
    g_assert_cmpuint(clawt_lrg_material_count(), ==, 4);
    g_assert_cmpuint(clawt_lrg_background_count(), ==, 5);
}

static void
test_palette_color_reads_every_spelling(void)
{
    static const gchar css[] =
        "@define-color a #ff0000;\n"
        "@define-color b #0f08;\n"
        "@define-color c rgb(0, 128, 255);\n"
        "@define-color d rgba(10, 20, 30, 0.5);\n"
        "@define-color e rgb(255 255 255 / 25%);\n"
        "@define-color f @a;\n"
        "@define-color g alpha(@a, 0.5);\n"
        "@define-color loop1 @loop2;\n"
        "@define-color loop2 @loop1;\n"
        "@define-color weird shade(@a, 1.2);\n"
        "@define-color aa #00ff00;\n";
    gdouble rgba[4];

    g_assert_true(clawt_palette_color(css, "a", rgba));
    g_assert_cmpfloat(rgba[0], ==, 1.0);
    g_assert_cmpfloat(rgba[3], ==, 1.0);

    g_assert_true(clawt_palette_color(css, "b", rgba));
    g_assert_cmpfloat(rgba[1], ==, 1.0);
    g_assert_cmpfloat_with_epsilon(rgba[3], 136.0 / 255.0, 1e-9);

    g_assert_true(clawt_palette_color(css, "c", rgba));
    g_assert_cmpfloat_with_epsilon(rgba[1], 128.0 / 255.0, 1e-9);

    g_assert_true(clawt_palette_color(css, "d", rgba));
    g_assert_cmpfloat(rgba[3], ==, 0.5);

    g_assert_true(clawt_palette_color(css, "e", rgba));
    g_assert_cmpfloat(rgba[3], ==, 0.25);

    g_assert_true(clawt_palette_color(css, "f", rgba));
    g_assert_cmpfloat(rgba[0], ==, 1.0);

    g_assert_true(clawt_palette_color(css, "g", rgba));
    g_assert_cmpfloat(rgba[3], ==, 0.5);

    /* "a" is a prefix of "aa": the name must match whole */
    g_assert_true(clawt_palette_color(css, "aa", rgba));
    g_assert_cmpfloat(rgba[0], ==, 0.0);
    g_assert_cmpfloat(rgba[1], ==, 1.0);

    /* unresolvable is FALSE, never black: the caller falls back */
    g_assert_false(clawt_palette_color(css, "loop1", rgba));
    g_assert_false(clawt_palette_color(css, "weird", rgba));
    g_assert_false(clawt_palette_color(css, "missing", rgba));
    g_assert_false(clawt_palette_color(NULL, "a", rgba));
}

static void
test_palette_color_reads_every_required_colour_of_mocha(void)
{
    ClawtAppearance *appearance = clawt_appearance_new();
    g_auto(GStrv) required = clawt_appearance_palette_missing("");
    const gchar *css;
    guint i;

    clawt_appearance_set_theme(appearance, CLAWT_THEME_CATPPUCCIN_MOCHA);
    /* the disk-palette getter answers only for files... */
    g_assert_null(clawt_appearance_get_palette_css(appearance));

    /* ...so the lrg client reads a built-in one through this */
    css = clawt_appearance_get_scheme_css(appearance);
    g_assert_nonnull(css);

    /* the shipped palette is wholly readable by clawtilla-lrg's reader */
    for (i = 0; required[i] != NULL; i++) {
        gdouble rgba[4];

        if (!clawt_palette_color(css, required[i], rgba))
            g_error("Mocha's %s is not readable", required[i]);
    }

    clawt_appearance_free(appearance);
}

/*
 * window_buttons: absent is automatic, each value survives a save and a
 * copy, and a typo is automatic -- never quietly one of the other two.
 */
static void
test_window_buttons_round_trip(void)
{
    g_autoptr(ClawtAppearance) appearance = clawt_appearance_new();
    g_autoptr(ClawtAppearance) absent = NULL;
    g_autoptr(ClawtAppearance) typo = NULL;
    guint n;

    g_assert_cmpint(clawt_appearance_get_window_buttons(appearance), ==,
                    CLAWT_WINDOW_BUTTONS_AUTO);
    g_assert_cmpuint(clawt_window_buttons_count(), ==, 3);

    for (n = 0; n < clawt_window_buttons_count(); n++) {
        ClawtWindowButtons value = clawt_window_buttons_nth(n);
        g_autoptr(ClawtAppearance) back = NULL;
        g_autoptr(ClawtAppearance) copy = NULL;
        g_autofree gchar *data = NULL;
        g_autofree gchar *line = NULL;

        clawt_appearance_set_window_buttons(appearance, value);
        data = clawt_appearance_to_data(appearance);
        line = g_strdup_printf("window_buttons: %s\n",
                               clawt_window_buttons_nick(value));
        g_assert_nonnull(strstr(data, line));

        back = clawt_appearance_parse(data, NULL);
        g_assert_nonnull(back);
        g_assert_cmpint(clawt_appearance_get_window_buttons(back), ==, value);

        copy = clawt_appearance_copy(appearance);
        g_assert_cmpint(clawt_appearance_get_window_buttons(copy), ==, value);
    }

    /* case-insensitive, like every other nick in the file */
    {
        g_autoptr(ClawtAppearance) upper =
            clawt_appearance_parse("window_buttons: HIDE\n", NULL);

        g_assert_cmpint(clawt_appearance_get_window_buttons(upper), ==,
                        CLAWT_WINDOW_BUTTONS_HIDE);
    }

    absent = clawt_appearance_parse("theme: catppuccin-mocha\n", NULL);
    g_assert_cmpint(clawt_appearance_get_window_buttons(absent), ==,
                    CLAWT_WINDOW_BUTTONS_AUTO);

    /* the typo is named on stderr, once */
    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*window_buttons 'hdie'*");
    typo = clawt_appearance_parse("window_buttons: hdie\n", NULL);
    g_test_assert_expected_messages();

    g_assert_nonnull(typo);
    g_assert_cmpint(clawt_appearance_get_window_buttons(typo), ==,
                    CLAWT_WINDOW_BUTTONS_AUTO);

    /* an out-of-range value through the setter is automatic too */
    clawt_appearance_set_window_buttons(appearance, (ClawtWindowButtons)42);
    g_assert_cmpint(clawt_appearance_get_window_buttons(appearance), ==,
                    CLAWT_WINDOW_BUTTONS_AUTO);
}

/*
 * What counts as a tiling session.  Each case is an environment of its
 * own, so nothing here depends on the session the tests run in.
 */
static void
test_window_manager_tiling(void)
{
    static const struct {
        const gchar *env[4];
        const gchar *expected;
    } cases[] = {
        /* gowl standalone and cmacs --gowl both export the socket */
        { { "GOWL_SOCKET=/run/user/1000/gowl.sock", NULL }, "gowl" },
        /* gowl's own session entry, GNOME last as a fallback name */
        { { "XDG_CURRENT_DESKTOP=gowl:wlroots:GNOME", NULL }, "gowl" },
        /* nested in GNOME: the socket outranks the inherited desktop */
        { { "XDG_CURRENT_DESKTOP=GNOME",
            "GOWL_SOCKET=/run/user/1000/gowl.sock", NULL }, "gowl" },
        { { "SWAYSOCK=/run/user/1000/sway-ipc.sock", NULL }, "sway" },
        { { "HYPRLAND_INSTANCE_SIGNATURE=abc", NULL }, "Hyprland" },
        { { "NIRI_SOCKET=/run/user/1000/niri.sock", NULL }, "niri" },
        { { "I3SOCK=/run/user/1000/i3/ipc", NULL }, "i3" },
        { { "XDG_CURRENT_DESKTOP=Hyprland", NULL }, "hyprland" },
        { { "XDG_CURRENT_DESKTOP=river", NULL }, "river" },
        { { "XDG_SESSION_DESKTOP=qtile", NULL }, "qtile" },
        { { "DESKTOP_SESSION=bspwm", NULL }, "bspwm" },
        /* floating desktops keep their buttons */
        { { "XDG_CURRENT_DESKTOP=GNOME", NULL }, NULL },
        { { "XDG_CURRENT_DESKTOP=KDE", "DESKTOP_SESSION=plasma", NULL },
          NULL },
        { { "XDG_CURRENT_DESKTOP=COSMIC", NULL }, NULL },
        { { "XDG_CURRENT_DESKTOP=wlroots", NULL }, NULL },
        /* an exported but empty socket says nothing */
        { { "SWAYSOCK=", "XDG_CURRENT_DESKTOP=GNOME", NULL }, NULL },
        { { NULL }, NULL }
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        const gchar *found = clawt_window_manager_tiling(cases[i].env);

        g_assert_cmpstr(found, ==, cases[i].expected);
    }
}

/*
 * show and hide answer themselves; auto asks the session.
 */
static void
test_window_buttons_shown(void)
{
    static const gchar * const tiled[] = {
        "GOWL_SOCKET=/run/user/1000/gowl.sock", NULL
    };
    static const gchar * const floating[] = {
        "XDG_CURRENT_DESKTOP=GNOME", NULL
    };

    g_assert_false(clawt_window_buttons_shown(CLAWT_WINDOW_BUTTONS_AUTO,
                                              tiled));
    g_assert_true(clawt_window_buttons_shown(CLAWT_WINDOW_BUTTONS_AUTO,
                                             floating));
    g_assert_true(clawt_window_buttons_shown(CLAWT_WINDOW_BUTTONS_SHOW,
                                             tiled));
    g_assert_false(clawt_window_buttons_shown(CLAWT_WINDOW_BUTTONS_HIDE,
                                              floating));
}

int
main(int argc, char *argv[])
{
    g_autofree gchar *config_home = NULL;
    gint result;

    /*
     * Before g_test_init(), and before anything can ask for a config
     * directory.
     *
     * g_get_user_config_dir() caches on first use, so setting this late
     * has no effect at all -- the same trap XDG_DATA_HOME already has
     * recorded against it in the computer tests.  Without it, palette
     * discovery reads the developer's own
     * ~/.config/clawtilla/palettes, and the scheme count becomes
     * whatever happens to be in there: a suite that passes on one
     * machine and fails on another, for a reason nothing names.
     */
    config_home = g_dir_make_tmp("clawt-appearance-XXXXXX", NULL);

    if (config_home != NULL)
        g_setenv("XDG_CONFIG_HOME", config_home, TRUE);

    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/appearance/every-theme-can-be-offered",
                    test_every_theme_can_be_offered);
    g_test_add_func("/appearance/unknown-theme-is-system",
                    test_an_unknown_theme_is_system);
    g_test_add_func("/appearance/defaults-defer",
                    test_defaults_defer_to_the_desktop);
    g_test_add_func("/appearance/css", test_a_font_reaches_the_stylesheet);
    g_test_add_func("/appearance/halves", test_each_half_is_independent);
    g_test_add_func("/appearance/css-injection",
                    test_a_quote_cannot_escape_the_stylesheet);
    g_test_add_func("/appearance/clamped", test_an_absurd_size_is_clamped);
    g_test_add_func("/appearance/clearing",
                    test_clearing_a_font_is_unset_not_empty);
    g_test_add_func("/appearance/round-trip",
                    test_settings_survive_the_round_trip);
    g_test_add_func("/appearance/defaults-round-trip",
                    test_the_defaults_round_trip);
    g_test_add_func("/appearance/the-palette-clears-aa",
                    test_the_palette_clears_aa);
    g_test_add_func("/appearance/palette-reaches-the-stylesheet",
                    test_a_palette_reaches_the_stylesheet);
    g_test_add_func("/appearance/palette-speaks-both-dialects",
                    test_a_palette_speaks_both_dialects);
    g_test_add_func("/appearance/no-palette-no-colour",
                    test_a_scheme_that_is_not_a_palette_emits_no_colour);
    g_test_add_func("/appearance/palette-names-its-scheme",
                    test_a_palette_names_the_scheme_it_needs);
    g_test_add_func("/appearance/palette-round-trip",
                    test_a_palette_survives_the_round_trip);
    g_test_add_func("/appearance/unknown-theme",
                    test_an_unknown_theme_falls_back);
    g_test_add_func("/appearance/avatar-ink", test_which_ink_is_legible);
    g_test_add_func("/appearance/avatar-one-colour-everywhere",
                    test_an_agent_is_one_colour_everywhere);
    g_test_add_func("/appearance/avatar-configured-wins",
                    test_a_configured_colour_wins_and_every_tone_is_legible);
    g_test_add_func("/appearance/avatar-ink-refuses",
                    test_a_colour_that_is_not_one_is_refused);
    g_test_add_func("/appearance/empty-file",
                    test_an_empty_file_is_the_defaults);
    g_test_add_func("/appearance/missing-file",
                    test_a_missing_file_is_not_an_error);
    g_test_add_func("/appearance/save-and-load",
                    test_saving_and_loading_a_file);
    g_test_add_func("/appearance/unset-measurements-emit-nothing",
                    test_unset_measurements_emit_nothing);
    g_test_add_func("/appearance/the-unit-reaches-the-stylesheet",
                    test_the_unit_reaches_the_stylesheet);
    g_test_add_func("/appearance/a-bare-number-is-still-pixels",
                    test_a_bare_number_is_still_pixels);
    g_test_add_func("/measure/parses-with-its-unit",
                    test_a_measure_parses_with_its_unit);
    g_test_add_func("/measure/round-trips-through-its-spelling",
                    test_a_measure_round_trips_through_its_spelling);
    g_test_add_func("/measure/the-shipped-column-is-a-share",
                    test_the_shipped_column_is_a_share_of_the_window);
    g_test_add_func("/measure/unlaid-out-gets-the-reference-column",
                    test_an_unlaid_out_window_gets_the_reference_column);
    g_test_add_func("/measure/a-character-count-carries-the-inset",
                    test_a_character_count_carries_the_inset);
    g_test_add_func("/measure/a-resolved-measure-fits-the-window",
                    test_a_resolved_measure_fits_the_window);
    g_test_add_func("/appearance/measurements-reach-the-stylesheet",
                    test_measurements_reach_the_stylesheet);
    g_test_add_func("/appearance/measurements-are-clamped",
                    test_measurements_are_clamped);
    g_test_add_func("/appearance/measurements-round-trip",
                    test_measurements_round_trip);

    g_test_add_func("/appearance/palette-on-disk-is-a-scheme",
                    test_a_palette_on_disk_becomes_a_scheme);
    g_test_add_func("/appearance/palette-is-selectable",
                    test_a_palette_is_selectable_and_reaches_the_sheet);
    g_test_add_func("/appearance/palette-without-a-header",
                    test_a_palette_without_a_header);
    g_test_add_func("/appearance/missing-palette-follows-the-system",
                    test_a_missing_palette_follows_the_system);
    g_test_add_func("/appearance/builtin-has-no-palette-sheet",
                    test_a_builtin_has_no_palette_sheet);

    g_test_add_func("/appearance/every-builtin-palette-is-complete",
                    test_every_builtin_palette_is_complete);
    g_test_add_func("/appearance/incomplete-palette-is-reported",
                    test_an_incomplete_palette_is_reported);
    g_test_add_func("/appearance/palette-in-either-dialect",
                    test_a_palette_may_be_written_in_either_dialect);
    g_test_add_func("/appearance/one-colour-not-inside-another",
                    test_one_colour_is_not_found_inside_another);
    g_test_add_func("/appearance/alerts-panel-colours",
                    test_the_alerts_panel_colours_reach_the_stylesheet);

    g_test_add_func("/appearance/markdown-code-font",
                    test_markdown_uses_the_chosen_code_font);
    g_test_add_func("/appearance/markdown-font-escaping",
                    test_a_font_name_cannot_break_the_markup);

    g_test_add_func("/appearance/descriptions-shown-by-default",
                    test_descriptions_are_shown_by_default);
    g_test_add_func("/appearance/descriptions-round-trip",
                    test_descriptions_round_trip);
    g_test_add_func("/appearance/absent-key-shows-descriptions",
                    test_an_absent_key_shows_descriptions);
    g_test_add_func("/appearance/unreadable-value-shows-descriptions",
                    test_an_unreadable_value_shows_descriptions);
    g_test_add_func("/appearance/descriptions-emit-no-css",
                    test_descriptions_emit_no_css);
    g_test_add_func("/appearance/sidebar-collapsed-round-trip",
                    test_sidebar_collapsed_round_trip);
    g_test_add_func("/appearance/sidebar-width-round-trip",
                    test_sidebar_width_round_trip);
    g_test_add_func("/appearance/animate-faces",
                    test_animate_faces_round_trip);
    g_test_add_func("/appearance/window-buttons/round-trip",
                    test_window_buttons_round_trip);
    g_test_add_func("/appearance/window-buttons/tiling-session",
                    test_window_manager_tiling);
    g_test_add_func("/appearance/window-buttons/shown",
                    test_window_buttons_shown);

    g_test_add_func("/appearance/office-view/round-trip", test_office_view_round_trip);
    g_test_add_func("/appearance/office-usage/round-trip", test_office_usage_round_trip);
    g_test_add_func("/appearance/lrg/defaults", test_lrg_keys_default_to_zero);
    g_test_add_func("/appearance/lrg/round-trip", test_lrg_keys_round_trip);
    g_test_add_func("/appearance/lrg/unknown-nick-is-default",
                    test_lrg_unknown_nick_is_the_default);
    g_test_add_func("/appearance/lrg/out-of-range",
                    test_lrg_out_of_range_values_are_clamped_or_dropped);
    g_test_add_func("/appearance/lrg/enumerations",
                    test_lrg_enumerations_walk_and_round_trip);
    g_test_add_func("/appearance/palette-color/spellings",
                    test_palette_color_reads_every_spelling);
    g_test_add_func("/appearance/palette-color/mocha-complete",
                    test_palette_color_reads_every_required_colour_of_mocha);

    result = g_test_run();

    /*
     * Removed after the run rather than by the test that made it: it is
     * the whole binary's XDG_CONFIG_HOME, so nothing before g_test_run()
     * returns may take it away.  Palette discovery writes into it, so
     * this is a tree and not a g_rmdir().
     */
    clawt_test_remove_tree(config_home);

    return result;
}
