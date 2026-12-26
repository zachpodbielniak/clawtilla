/*
 * web-ui.c - The page shell and the pieces every view is built from
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "web-ui.h"
#include "web-pages.h"

#include <string.h>
#include <libsoup/soup.h>

const gchar *clawt_web_stylesheet(void);

/* ── Small helpers ───────────────────────────────────────────────── */

void
clawt_web_add(gpointer parent, gpointer child)
{
    g_return_if_fail(HTMX_IS_NODE(parent));
    g_return_if_fail(HTMX_IS_NODE(child));

    htmx_node_add_child(HTMX_NODE(parent), HTMX_NODE(child));
    g_object_unref(child);
}

gchar *
clawt_web_agent_url(const gchar *agent_id, ClawtPage view)
{
    g_autofree gchar *escaped = NULL;

    if (agent_id == NULL)
        return g_strdup("/");

    /*
     * Percent-encoded because an agent id reaches this from a config file
     * somebody edits.  The daemon does not require it to be a word, and a
     * "?" or "#" in one would otherwise silently take the rest of the
     * path into the query string.
     */
    escaped = g_uri_escape_string(agent_id, NULL, FALSE);

    return g_strdup_printf("/a/%s/%s", escaped, clawt_page_nick(view));
}

HtmxElement *
clawt_web_section_subnav(const gchar *agent_id, ClawtPage view)
{
    ClawtSection section = clawt_page_section(view);
    guint n = clawt_section_page_count(section);
    g_autoptr(HtmxDiv) nav = NULL;
    guint i;

    /*
     * Nothing at all for a section that is one page.  A row holding a
     * single tab reads as a control that does nothing, and it would cost
     * every page in Chat and Computer a strip of the window to say so.
     */
    if (agent_id == NULL || n < 2)
        return NULL;

    nav = htmx_div_new();
    htmx_element_add_class(HTMX_ELEMENT(nav), "subnav");
    htmx_element_add_class(HTMX_ELEMENT(nav), "section-subnav");

    for (i = 0; i < n; i++) {
        ClawtPage page = clawt_section_page_nth(section, i);
        g_autofree gchar *url = clawt_web_agent_url(agent_id, page);
        g_autoptr(HtmxA) tab = htmx_a_new_with_href(url);

        htmx_element_add_class(HTMX_ELEMENT(tab), "subnav-tab");
        htmx_node_set_text_content(HTMX_NODE(tab), clawt_page_label(page));

        if (page == view)
            htmx_element_set_attribute(HTMX_ELEMENT(tab), "aria-current",
                                       "page");

        htmx_node_add_child(HTMX_NODE(nav), HTMX_NODE(tab));
    }

    return HTMX_ELEMENT(g_steal_pointer(&nav));
}

gchar *
clawt_web_relative_time(gint64 timestamp)
{
    gint64 now;
    gint64 delta;

    if (timestamp <= 0)
        return g_strdup("");

    now = g_get_real_time() / G_USEC_PER_SEC;
    delta = now - timestamp;

    if (delta < 0)
        return g_strdup("just now");
    if (delta < 60)
        return g_strdup_printf("%" G_GINT64_FORMAT "s ago", delta);
    if (delta < 3600)
        return g_strdup_printf("%" G_GINT64_FORMAT "m ago", delta / 60);
    if (delta < 86400)
        return g_strdup_printf("%" G_GINT64_FORMAT "h ago", delta / 3600);

    return g_strdup_printf("%" G_GINT64_FORMAT "d ago", delta / 86400);
}

gchar *
clawt_web_one_line(const gchar *text, glong limit)
{
    g_autofree gchar *flat = NULL;
    gchar *p;
    glong length;

    if (text == NULL)
        return g_strdup("");

    flat = g_strdup(text);

    for (p = flat; *p != '\0'; p++) {
        if (*p == '\n' || *p == '\r' || *p == '\t')
            *p = ' ';
    }

    g_strstrip(flat);

    /*
     * Measured in characters rather than bytes.  Truncating a UTF-8
     * string by byte count cuts a multi-byte character in half, and the
     * result is not a string -- htmx-glib escapes it into the page and
     * the browser renders a replacement glyph where a word was.
     */
    length = g_utf8_strlen(flat, -1);

    if (limit <= 0 || length <= limit)
        return g_steal_pointer(&flat);

    {
        const gchar *cut = g_utf8_offset_to_pointer(flat, limit);
        g_autofree gchar *head = g_strndup(flat, (gsize)(cut - flat));

        return g_strdup_printf("%s…", head);
    }
}

/* ── Pieces ──────────────────────────────────────────────────────── */

HtmxSpan *
clawt_web_badge(const gchar *text, const gchar *tone)
{
    g_autoptr(HtmxSpan) span = htmx_span_new();
    g_autofree gchar *css = NULL;

    htmx_element_add_class(HTMX_ELEMENT(span), "badge");

    css = g_strdup_printf("badge-%s", tone != NULL ? tone : "neutral");
    htmx_element_add_class(HTMX_ELEMENT(span), css);
    htmx_node_set_text_content(HTMX_NODE(span), text != NULL ? text : "");

    return (HtmxSpan *)g_steal_pointer(&span);
}

/*
 * An object member, or NULL.  Here rather than clawt_web_member_object(),
 * which lives with the app and is not linked into the render test.
 */
static JsonObject *
object_member(JsonObject *object, const gchar *name)
{
    JsonNode *node;

    if (object == NULL || !json_object_has_member(object, name))
        return NULL;

    node = json_object_get_member(object, name);

    return JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static JsonArray *
array_member(JsonObject *object, const gchar *name)
{
    JsonNode *node;

    if (object == NULL || !json_object_has_member(object, name))
        return NULL;

    node = json_object_get_member(object, name);

    return JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

HtmxSpan *
clawt_web_failover_badge(JsonObject *agent)
{
    g_autoptr(HtmxSpan) badge = NULL;
    g_autofree gchar *text = NULL;
    const gchar *message;

    /*
     * The text and the question "is it on one" are the library's, which
     * the GTK and lrg clients ask too -- three spellings of the badge
     * would differ the first time somebody reworded one.
     */
    text = clawt_failover_badge(object_member(agent, "failover"));

    if (text == NULL)
        return NULL;

    message = clawt_ipc_payload_string(agent, "failover_message");
    badge = clawt_web_badge(text, "warn");
    htmx_element_set_attribute(HTMX_ELEMENT(badge), "title",
                               message != NULL ? message : text);

    return (HtmxSpan *)g_steal_pointer(&badge);
}

const gchar *
clawt_web_state_tone(const gchar *state)
{
    if (g_strcmp0(state, "running") == 0)
        return "good";
    if (g_strcmp0(state, "error") == 0 || g_strcmp0(state, "shadow") == 0)
        return "bad";
    if (g_strcmp0(state, "starting") == 0 ||
        g_strcmp0(state, "stopping") == 0 ||
        g_strcmp0(state, "degraded") == 0)
        return "warn";

    return "neutral";
}

/* ── Generated faces (0.53.0) ─────────────────────────────────────── */

static GHashTable *noted_faces = NULL;   /* agent id -> resolved face */

void
clawt_web_face_note(const gchar *agent_id, const gchar *face)
{
    g_return_if_fail(agent_id != NULL);

    if (noted_faces == NULL)
        noted_faces = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                            g_free);

    if (face == NULL)
        g_hash_table_remove(noted_faces, agent_id);
    else
        g_hash_table_replace(noted_faces, g_strdup(agent_id), g_strdup(face));
}

gint
clawt_web_face_for(const gchar *agent_id)
{
    const gchar *noted = NULL;
    gint shape;

    if (noted_faces != NULL && agent_id != NULL)
        noted = g_hash_table_lookup(noted_faces, agent_id);

    if (noted == NULL)
        return clawt_face_resolve(agent_id, NULL);

    /* a shape this build does not know is the disc, as in GTK and lrg */
    shape = clawt_face_shape_lookup(noted);

    return (shape == -2) ? CLAWT_FACE_INITIALS : shape;
}

GPtrArray *
clawt_web_face_changes(const gchar *saved_face, const gchar *face,
                       const gchar *saved_color, const gchar *color)
{
    GPtrArray *keys = g_ptr_array_new_with_free_func(g_free);

    if (face != NULL &&
        g_strcmp0(face, saved_face != NULL ? saved_face : "") != 0)
        g_ptr_array_add(keys, g_strdup("face"));
    if (color != NULL &&
        g_strcmp0(color, saved_color != NULL ? saved_color : "") != 0)
        g_ptr_array_add(keys, g_strdup("color"));

    return keys;
}

/* One radio and its tile, inside a <label> so the tile is the target. */
static HtmxElement *
picker_choice(const gchar *group, const gchar *value, gboolean checked,
              const gchar *tile_html, const gchar *title)
{
    g_autoptr(HtmxLabel) label = htmx_label_new();
    g_autoptr(HtmxInput) radio = htmx_input_new(HTMX_INPUT_RADIO);
    g_autoptr(HtmxSpan) tile = htmx_span_new();

    htmx_input_set_name(radio, group);
    htmx_element_set_attribute(HTMX_ELEMENT(radio), "value", value);
    if (checked)
        htmx_element_set_attribute(HTMX_ELEMENT(radio), "checked", "checked");
    htmx_element_set_attribute(HTMX_ELEMENT(label), "title", title);
    htmx_element_add_class(HTMX_ELEMENT(label),
                           g_strcmp0(group, "face") == 0 ? "face-tile"
                                                         : "face-swatch");
    htmx_node_set_html_content(HTMX_NODE(tile), tile_html);
    htmx_node_add_child(HTMX_NODE(label), HTMX_NODE(radio));
    htmx_node_add_child(HTMX_NODE(label), HTMX_NODE(tile));

    return HTMX_ELEMENT(g_steal_pointer(&label));
}

HtmxElement *
clawt_web_face_picker(const gchar *agent_id, const gchar *face,
                      const gchar *color)
{
    g_autoptr(HtmxFieldset) fieldset = htmx_fieldset_new();
    HtmxElement *set = HTMX_ELEMENT(fieldset);
    g_autoptr(HtmxDiv) preview = htmx_div_new();
    g_autoptr(HtmxDiv) shapes = htmx_div_new();
    g_autoptr(HtmxDiv) swatches = htmx_div_new();
    g_autoptr(HtmxButton) shuffle = htmx_button_new();
    const gchar *automatic_color = clawt_avatar_color(agent_id, agent_id,
                                                      NULL);
    gint chosen_shape = clawt_face_shape_lookup(face);
    const gchar *chosen_color = (clawt_color_ink(color) != NULL) ? color : "";
    const gchar *paint = (*chosen_color != '\0') ? chosen_color
                                                  : automatic_color;
    guint32 seed = clawt_face_seed(agent_id);
    guint i;

    htmx_element_add_class(set, "face-picker");
    htmx_element_set_attribute(set, "data-auto-color", automatic_color);

    /* ── The preview: the chosen shape, or the letters ── */
    htmx_element_add_class(HTMX_ELEMENT(preview), "face-preview");
    {
        gint shown = (chosen_shape == -2) ? clawt_face_resolve(agent_id, NULL)
                                          : chosen_shape;

        if (shown == CLAWT_FACE_INITIALS) {
            htmx_node_set_html_content(HTMX_NODE(preview),
                                       "<span class=\"face-initials\">Aa"
                                       "</span>");
        } else {
            g_autofree gchar *svg = clawt_face_svg(shown, paint, 96, NULL,
                                                   seed, TRUE);

            htmx_node_set_html_content(HTMX_NODE(preview), svg);
        }
    }
    htmx_node_add_child(HTMX_NODE(set), HTMX_NODE(preview));

    htmx_element_add_class(HTMX_ELEMENT(shuffle), "btn");
    htmx_element_add_class(HTMX_ELEMENT(shuffle), "face-shuffle");
    htmx_element_set_attribute(HTMX_ELEMENT(shuffle), "type", "button");
    htmx_element_set_attribute(HTMX_ELEMENT(shuffle), "title",
                               "A random shape and colour");
    htmx_node_set_text_content(HTMX_NODE(shuffle), "Shuffle");
    htmx_node_add_child(HTMX_NODE(set), HTMX_NODE(shuffle));

    /* ── Shapes: automatic, each shape, initials ── */
    htmx_element_add_class(HTMX_ELEMENT(shapes), "face-shapes");
    {
        g_autofree gchar *svg = clawt_face_svg(
            clawt_face_resolve(agent_id, NULL), paint, 32, NULL, seed, TRUE);

        clawt_web_add(shapes, picker_choice("face", "", chosen_shape == -2,
                                            svg, "Automatic: picked from the "
                                            "agent's id"));
    }
    for (i = 0; i < clawt_face_shape_count(); i++) {
        g_autofree gchar *svg = clawt_face_svg((gint)i, paint, 32, NULL, seed,
                                               TRUE);

        clawt_web_add(shapes, picker_choice(
            "face", clawt_face_shape_name((gint)i), chosen_shape == (gint)i,
            svg, clawt_face_shape_label((gint)i)));
    }
    clawt_web_add(shapes, picker_choice(
        "face", CLAWT_FACE_INITIALS_NAME, chosen_shape == CLAWT_FACE_INITIALS,
        "<span class=\"face-initials\">Aa</span>", "Initials: the letter disc"));
    htmx_node_add_child(HTMX_NODE(set), HTMX_NODE(shapes));

    /* ── Colours: automatic, then the palette ── */
    htmx_element_add_class(HTMX_ELEMENT(swatches), "face-swatches");
    {
        g_autofree gchar *dot = g_strdup_printf(
            "<span class=\"dot-swatch auto\" style=\"background:%s\"></span>",
            automatic_color);

        clawt_web_add(swatches, picker_choice("color", "",
                                              *chosen_color == '\0', dot,
                                              "Automatic: a tone from the id"));
    }
    for (i = 0; i < CLAWT_FACE_PALETTE_SIZE; i++) {
        const gchar *hex = clawt_face_palette_color(i);
        g_autofree gchar *dot = g_strdup_printf(
            "<span class=\"dot-swatch\" style=\"background:%s\"></span>", hex);

        clawt_web_add(swatches, picker_choice(
            "color", hex, g_ascii_strcasecmp(chosen_color, hex) == 0, dot,
            hex));
    }

    /* a colour that is not a swatch is kept, shown as one more */
    if (*chosen_color != '\0') {
        gboolean known = FALSE;

        for (i = 0; i < CLAWT_FACE_PALETTE_SIZE; i++)
            if (g_ascii_strcasecmp(chosen_color,
                                   clawt_face_palette_color(i)) == 0)
                known = TRUE;
        if (!known) {
            g_autofree gchar *dot = g_strdup_printf(
                "<span class=\"dot-swatch\" style=\"background:%s\"></span>",
                chosen_color);

            clawt_web_add(swatches, picker_choice("color", chosen_color, TRUE,
                                                  dot, chosen_color));
        }
    }
    htmx_node_add_child(HTMX_NODE(set), HTMX_NODE(swatches));

    return HTMX_ELEMENT(g_steal_pointer(&fieldset));
}

gchar *
clawt_web_face_svg(const gchar *name, const gchar *agent_id,
                   const gchar *color, guint size, gboolean animated)
{
    const gchar *key = (agent_id != NULL) ? agent_id : name;
    gint shape = clawt_web_face_for(key);

    if (shape == CLAWT_FACE_INITIALS)
        return NULL;

    return clawt_face_svg(shape, clawt_avatar_color(agent_id, name, color),
                          size, NULL, clawt_face_seed(key), animated);
}

HtmxElement *
clawt_web_avatar(const gchar *name, const gchar *agent_id,
                 gboolean has_avatar, const gchar *color,
                 const gchar *css_class)
{
    const gchar *ink = clawt_color_ink(color);

    if (has_avatar && agent_id != NULL) {
        g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL, FALSE);
        g_autofree gchar *url = g_strdup_printf("/a/%s/avatar", escaped);
        g_autoptr(HtmxImg) picture = htmx_img_new_with_src(url, name);

        htmx_element_add_class(HTMX_ELEMENT(picture), css_class);
        htmx_element_add_class(HTMX_ELEMENT(picture), "web-avatar-img");

        return HTMX_ELEMENT(g_steal_pointer(&picture));
    }

    /*
     * The generated face: an inline SVG, so the stylesheet can blink it
     * and the page-head script can turn its eyes -- an <img> of the same
     * SVG would be a sealed document neither can reach.  The colour is
     * clawt_avatar_color()'s, the one GTK and lrg paint, rather than a
     * tone class: a face's eyes are chosen against its body colour, so
     * the body has to be a colour this side knows.
     */
    {
        const gchar *key = (agent_id != NULL) ? agent_id : name;
        gint shape = clawt_web_face_for(key);

        if (shape != CLAWT_FACE_INITIALS) {
            g_autoptr(HtmxSpan) holder = htmx_span_new();
            g_autofree gchar *svg = clawt_web_face_svg(name, agent_id, color,
                                                       32, TRUE);

            htmx_element_add_class(HTMX_ELEMENT(holder), css_class);
            htmx_element_add_class(HTMX_ELEMENT(holder), "web-face");
            htmx_element_set_attribute(HTMX_ELEMENT(holder), "data-face",
                                       clawt_face_shape_name(shape));
            htmx_element_set_attribute(HTMX_ELEMENT(holder), "title",
                                       name != NULL ? name : "");
            htmx_node_set_html_content(HTMX_NODE(holder), svg);

            return HTMX_ELEMENT(g_steal_pointer(&holder));
        }
    }

    {
        g_autoptr(HtmxSpan) face = htmx_span_new();
        gunichar first;
        gchar initial[8] = { 0 };

        htmx_element_add_class(HTMX_ELEMENT(face), css_class);

        first = g_utf8_get_char_validated(name, -1);

        if (first != (gunichar)-1 && first != (gunichar)-2)
            g_unichar_to_utf8(g_unichar_toupper(first), initial);

        htmx_node_set_text_content(HTMX_NODE(face), initial);

        if (ink != NULL) {
            g_autofree gchar *style = g_strdup_printf(
                "background:%s;color:%s", color, ink);

            htmx_element_set_attribute(HTMX_ELEMENT(face), "style", style);
        } else {
            /*
             * One of the sheet's own tones, rather than a colour
             * computed here -- so a palette recolours the faces with
             * everything else.  Which tone is clawt_avatar_tone()'s,
             * keyed on the agent's id: the transcript passes the sender
             * and the fleet the display name, and hashing the name made
             * one agent two colours.
             */
            g_autofree gchar *cls = g_strdup_printf(
                "avatar-tone-%u", clawt_avatar_tone(agent_id, name));

            htmx_element_add_class(HTMX_ELEMENT(face), cls);
        }

        return HTMX_ELEMENT(g_steal_pointer(&face));
    }
}

HtmxHeading *
clawt_web_section_title(const gchar *text)
{
    g_autoptr(HtmxHeading) heading = htmx_heading_new(2);

    htmx_element_add_class(HTMX_ELEMENT(heading), "section");
    htmx_node_set_text_content(HTMX_NODE(heading), text != NULL ? text : "");

    return (HtmxHeading *)g_steal_pointer(&heading);
}

HtmxP *
clawt_web_text(const gchar *text, const gchar *css_class)
{
    g_autoptr(HtmxP) para = htmx_p_new();

    if (css_class != NULL)
        htmx_element_add_class(HTMX_ELEMENT(para), css_class);

    htmx_node_set_text_content(HTMX_NODE(para), text != NULL ? text : "");

    return (HtmxP *)g_steal_pointer(&para);
}

HtmxDiv *
clawt_web_notice(const gchar *text, const gchar *tone)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();

    htmx_element_add_class(HTMX_ELEMENT(box), "notice");

    if (tone != NULL && *tone != '\0') {
        g_autofree gchar *css = g_strdup_printf("notice-%s", tone);

        htmx_element_add_class(HTMX_ELEMENT(box), css);
    }

    htmx_node_set_text_content(HTMX_NODE(box), text != NULL ? text : "");

    return (HtmxDiv *)g_steal_pointer(&box);
}

static const gchar *
limits_block_id(JsonObject *agent)
{
    JsonNode *node;

    if (agent == NULL || !json_object_has_member(agent, "id"))
        return NULL;

    node = json_object_get_member(agent, "id");

    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return NULL;

    return json_node_get_string(node);
}

HtmxDiv *
clawt_web_container_limits_block(JsonObject *agent)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autofree gchar *detail = clawt_container_agent_detail(agent);
    g_autofree gchar *pressure = clawt_container_memory_pressure_text(
        limits_block_id(agent), agent);

    htmx_element_add_class(HTMX_ELEMENT(box), "container-limits");

    if (detail != NULL)
        clawt_web_add(box, clawt_web_text(detail, "small"));

    if (pressure != NULL)
        clawt_web_add(box, clawt_web_notice(pressure, ""));

    return (HtmxDiv *)g_steal_pointer(&box);
}

HtmxDiv *
clawt_web_card(const gchar *title, const gchar *subtitle)
{
    g_autoptr(HtmxDiv) card = htmx_div_new();
    g_autoptr(HtmxDiv) body = htmx_div_new();

    htmx_element_add_class(HTMX_ELEMENT(card), "card");

    if (title != NULL) {
        g_autoptr(HtmxHeading) heading = htmx_heading_new(3);

        htmx_element_add_class(HTMX_ELEMENT(heading), "card-title");
        htmx_node_set_text_content(HTMX_NODE(heading), title);
        htmx_node_add_child(HTMX_NODE(card), HTMX_NODE(heading));
    }

    if (subtitle != NULL) {
        g_autoptr(HtmxP) sub = htmx_p_new();

        htmx_element_add_class(HTMX_ELEMENT(sub), "card-sub");
        htmx_node_set_text_content(HTMX_NODE(sub), subtitle);
        htmx_node_add_child(HTMX_NODE(card), HTMX_NODE(sub));
    }

    htmx_element_add_class(HTMX_ELEMENT(body), "card-body");
    htmx_node_add_child(HTMX_NODE(card), HTMX_NODE(body));

    return (HtmxDiv *)g_steal_pointer(&card);
}

HtmxElement *
clawt_web_card_body(HtmxDiv *card)
{
    GList *children;
    GList *last;

    g_return_val_if_fail(HTMX_IS_DIV(card), NULL);

    /*
     * The body is the last child by construction, which is why it is
     * added last in clawt_web_card().  Searching by class would be a
     * second answer to the same question and would go wrong the first
     * time somebody added a class to it.
     */
    children = htmx_node_get_children(HTMX_NODE(card));
    last = g_list_last(children);

    if (last == NULL)
        return HTMX_ELEMENT(card);

    return HTMX_ELEMENT(last->data);
}

HtmxDiv *
clawt_web_row(const gchar *title, const gchar *value)
{
    g_autoptr(HtmxDiv) row = htmx_div_new();
    g_autoptr(HtmxSpan) label = htmx_span_new();
    g_autoptr(HtmxSpan) text = htmx_span_new();

    htmx_element_add_class(HTMX_ELEMENT(row), "row");

    htmx_element_add_class(HTMX_ELEMENT(label), "row-title");
    htmx_node_set_text_content(HTMX_NODE(label), title != NULL ? title : "");
    htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(label));

    htmx_element_add_class(HTMX_ELEMENT(text), "row-value");
    htmx_node_set_text_content(HTMX_NODE(text), value != NULL ? value : "—");
    htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(text));

    return (HtmxDiv *)g_steal_pointer(&row);
}

HtmxDiv *
clawt_web_empty(const gchar *text, const gchar *detail)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(HtmxP) title = htmx_p_new();

    htmx_element_add_class(HTMX_ELEMENT(box), "empty");

    htmx_element_add_class(HTMX_ELEMENT(title), "empty-title");
    htmx_node_set_text_content(HTMX_NODE(title), text != NULL ? text : "");
    htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(title));

    if (detail != NULL) {
        g_autoptr(HtmxP) sub = htmx_p_new();

        htmx_element_add_class(HTMX_ELEMENT(sub), "empty-detail");
        htmx_node_set_text_content(HTMX_NODE(sub), detail);
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(sub));
    }

    return (HtmxDiv *)g_steal_pointer(&box);
}

HtmxButton *
clawt_web_button(const gchar *label, const gchar *variant)
{
    g_autoptr(HtmxButton) button = htmx_button_new_with_label(
        label != NULL ? label : "");

    htmx_element_add_class(HTMX_ELEMENT(button), "btn");

    if (variant != NULL && g_strcmp0(variant, "default") != 0) {
        g_autofree gchar *css = g_strdup_printf("btn-%s", variant);

        htmx_element_add_class(HTMX_ELEMENT(button), css);
    }

    return (HtmxButton *)g_steal_pointer(&button);
}

HtmxButton *
clawt_web_post_button(const gchar *label, const gchar *action,
                      const gchar *variant, const gchar *confirm)
{
    g_autoptr(HtmxButton) button = clawt_web_button(label, variant);

    htmx_element_set_hx_post(HTMX_ELEMENT(button), action);

    /*
     * The whole page is replaced rather than a fragment.  An action here
     * changes an agent's state, and the state is shown in the sidebar,
     * the topbar and the view at once -- three targets, which is three
     * chances for one of them to be left showing the previous answer.
     */
    htmx_element_set_hx_target(HTMX_ELEMENT(button), "body");
    htmx_element_set_attribute(HTMX_ELEMENT(button), "hx-swap",
                               "innerHTML show:no-scroll");

    if (confirm != NULL)
        htmx_element_set_hx_confirm(HTMX_ELEMENT(button), confirm);

    return (HtmxButton *)g_steal_pointer(&button);
}

HtmxElement *
clawt_web_agent_row_menu(const gchar *agent_id, guint unread, gboolean muted)
{
    g_autoptr(HtmxElement) details = NULL;
    g_autoptr(HtmxElement) summary = NULL;
    g_autoptr(HtmxDiv) items = NULL;
    g_autofree gchar *escaped = NULL;

    if (agent_id == NULL)
        return NULL;

    details = HTMX_ELEMENT(htmx_details_new());
    summary = HTMX_ELEMENT(htmx_summary_new());
    items = htmx_div_new();
    escaped = g_uri_escape_string(agent_id, NULL, FALSE);

    htmx_element_add_class(details, "row-menu");
    htmx_element_set_attribute(details, "data-agent", agent_id);

    /*
     * A summary that says what the menu is for, for a reader who opens
     * it with the keyboard; the script opens it on right-click.
     */
    htmx_node_set_text_content(HTMX_NODE(summary), "Actions");
    htmx_element_set_attribute(summary, "aria-label", "Agent actions");
    htmx_node_add_child(HTMX_NODE(details), HTMX_NODE(summary));
    htmx_element_add_class(HTMX_ELEMENT(items), "row-menu-items");

    /*
     * Mark as read, worded with the count -- and present but disabled
     * with nothing to read, as the GTK and lrg menus grey it: the menu
     * always exists now that Mute is in it, and an item that comes and
     * goes moves the one under it.
     */
    {
        g_autofree gchar *action = g_strdup_printf("/a/%s/read", escaped);
        g_autofree gchar *label = clawt_agent_menu_read_label(unread);
        g_autoptr(HtmxButton) read = clawt_web_post_button(label, action,
                                                           "default", NULL);

        if (unread == 0)
            htmx_element_set_attribute(HTMX_ELEMENT(read), "disabled",
                                       "disabled");

        clawt_web_add(items, g_steal_pointer(&read));
    }

    /*
     * Mute notifications / Unmute, one item that flips, in libclawt's
     * words.  A mute holds everywhere: every client's totals and the
     * push and desktop notifiers.
     */
    {
        g_autofree gchar *action = g_strdup_printf(
            muted ? "/a/%s/unmute" : "/a/%s/mute", escaped);
        g_autofree gchar *label = clawt_agent_menu_mute_label(muted);

        clawt_web_add(items, clawt_web_post_button(label, action, "default",
                                                   NULL));
    }

    htmx_node_add_child(HTMX_NODE(details), HTMX_NODE(items));

    return g_steal_pointer(&details);
}

/* ── The notification list (web-alerts.c draws the page) ─────────── */

/*
 * Readers for a reply's members, here rather than clawt_web_member() and
 * its siblings, which live with the app and are not linked into the
 * render test -- the reason object_member() above exists too.  A member
 * that is missing, null, or of another type is the fallback.
 */
static const gchar *
notice_string(JsonObject *object, const gchar *name, const gchar *fallback)
{
    JsonNode *node;

    if (object == NULL || !json_object_has_member(object, name))
        return fallback;

    node = json_object_get_member(object, name);

    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return fallback;

    return json_node_get_string(node);
}

static gint64
notice_int(JsonObject *object, const gchar *name, gint64 fallback)
{
    JsonNode *node;

    if (object == NULL || !json_object_has_member(object, name))
        return fallback;

    node = json_object_get_member(object, name);

    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_INT64)
        return fallback;

    return json_node_get_int(node);
}

static gboolean
notice_bool(JsonObject *object, const gchar *name, gboolean fallback)
{
    JsonNode *node;

    if (object == NULL || !json_object_has_member(object, name))
        return fallback;

    node = json_object_get_member(object, name);

    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_BOOLEAN)
        return fallback;

    return json_node_get_boolean(node);
}

/* A member array of a notice.list reply, or NULL. */
static JsonArray *
notices_array(JsonObject *reply, const gchar *member)
{
    if (reply == NULL || !json_object_has_member(reply, member) ||
        !JSON_NODE_HOLDS_ARRAY(json_object_get_member(reply, member)))
        return NULL;

    return json_object_get_array_member(reply, member);
}

static gboolean
notice_in_scope(const gchar *agent, const gchar *scope)
{
    return scope == NULL || g_strcmp0(agent, scope) == 0;
}

/* `?<key>=<value>`, escaped, on @path. */
static gchar *
notice_action(const gchar *path, const gchar *key, const gchar *value)
{
    g_autofree gchar *escaped = g_uri_escape_string(value != NULL ? value
                                                                  : "",
                                                    NULL, FALSE);

    return g_strdup_printf("%s?%s=%s", path, key, escaped);
}

/*
 * One row: a line, a caption, where it goes, and its menu as the next
 * sibling -- the shape the agent list uses, so the page script's
 * right-click handler opens it the same way.
 */
static void
notice_row(HtmxDiv *list, const gchar *line, const gchar *caption,
           const gchar *href, const gchar *tone, gboolean unread,
           HtmxDiv *items)
{
    g_autoptr(HtmxElement) row = NULL;
    g_autoptr(HtmxElement) details = HTMX_ELEMENT(htmx_details_new());
    g_autoptr(HtmxElement) summary = HTMX_ELEMENT(htmx_summary_new());
    g_autoptr(HtmxDiv) text = htmx_div_new();

    row = (href != NULL) ? HTMX_ELEMENT(htmx_a_new_with_href(href))
                         : HTMX_ELEMENT(htmx_div_new());
    htmx_element_add_class(row, "notice-row");
    htmx_element_add_class(row, "alert-row");

    if (tone != NULL)
        htmx_element_add_class(row, tone);

    if (unread)
        htmx_element_add_class(row, "alert-unread");

    htmx_element_add_class(HTMX_ELEMENT(text), "alert-text");
    htmx_node_set_text_content(HTMX_NODE(text), line != NULL ? line : "");
    htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(text));

    if (caption != NULL && *caption != '\0') {
        g_autoptr(HtmxDiv) meta = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(meta), "alert-meta");
        htmx_element_add_class(HTMX_ELEMENT(meta), "muted");
        htmx_node_set_text_content(HTMX_NODE(meta), caption);
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(meta));
    }

    htmx_node_add_child(HTMX_NODE(list), HTMX_NODE(row));

    htmx_element_add_class(details, "row-menu");
    htmx_node_set_text_content(HTMX_NODE(summary), "Actions");
    htmx_element_set_attribute(summary, "aria-label", "Notification actions");
    htmx_node_add_child(HTMX_NODE(details), HTMX_NODE(summary));
    htmx_element_add_class(HTMX_ELEMENT(items), "row-menu-items");
    htmx_node_add_child(HTMX_NODE(details), HTMX_NODE(items));
    htmx_node_add_child(HTMX_NODE(list), HTMX_NODE(details));
}

static void
notice_heading(HtmxDiv *view, const gchar *title, guint count)
{
    g_autofree gchar *text = g_strdup_printf("%s (%u)", title, count);
    g_autoptr(HtmxHeading) heading = htmx_heading_new(3);

    htmx_element_add_class(HTMX_ELEMENT(heading), "notice-section");
    htmx_node_set_text_content(HTMX_NODE(heading), text);
    htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(heading));
}

/* Appends @list under a heading when it holds anything. */
static void
notice_section(HtmxDiv *view, const gchar *title, guint count, HtmxDiv *list)
{
    if (count == 0)
        return;

    notice_heading(view, title, count);
    htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(list));
}

static guint
notice_chats(HtmxDiv *view, JsonObject *reply, const gchar *scope)
{
    JsonArray *chats = notices_array(reply, "chats");
    g_autoptr(HtmxDiv) list = htmx_div_new();
    guint count = 0;
    guint i;

    for (i = 0; chats != NULL && i < json_array_get_length(chats); i++) {
        JsonObject *chat = json_array_get_object_element(chats, i);
        const gchar *agent = notice_string(chat, "agent", NULL);
        const gchar *room = notice_string(chat, "room", NULL);
        guint unread = (guint)notice_int(chat, "unread", 0);
        g_autofree gchar *line = NULL;
        g_autofree gchar *href = NULL;
        g_autofree gchar *read = NULL;
        g_autofree gchar *label = NULL;
        g_autoptr(HtmxDiv) items = htmx_div_new();

        if (room == NULL || !notice_in_scope(agent, scope))
            continue;

        if (agent != NULL) {
            href = clawt_web_agent_url(agent, CLAWT_PAGE_CHAT);
        } else {
            g_autofree gchar *escaped = g_uri_escape_string(room, NULL,
                                                            FALSE);

            href = g_strdup_printf("/r/%s", escaped);
        }

        line = g_strdup_printf("%s · %u unread",
                               agent != NULL ? agent
                                   : notice_string(chat, "name", room),
                               unread);
        read = notice_action("/alerts/chat-read", "room", room);
        label = clawt_agent_menu_read_label(unread);
        clawt_web_add(items, clawt_web_post_button(label, read, "default",
                                                   NULL));

        if (agent != NULL) {
            g_autofree gchar *mute = notice_action("/alerts/mute", "agent",
                                                   agent);
            g_autofree gchar *words = clawt_agent_menu_mute_label(FALSE);

            clawt_web_add(items, clawt_web_post_button(words, mute,
                                                       "default", NULL));
        }

        notice_row(list, line, NULL, href, NULL, TRUE, items);
        count++;
    }

    notice_section(view, "Chats", count, list);

    return count;
}

static guint
notice_decisions(HtmxDiv *view, JsonObject *reply, const gchar *scope)
{
    JsonArray *decisions = notices_array(reply, "decisions");
    g_autoptr(HtmxDiv) list = htmx_div_new();
    guint count = 0;
    guint i;

    for (i = 0; decisions != NULL && i < json_array_get_length(decisions);
         i++) {
        JsonObject *decision = json_array_get_object_element(decisions, i);
        const gchar *agent = notice_string(decision, "agent", NULL);
        g_autoptr(HtmxDiv) items = htmx_div_new();
        g_autoptr(HtmxA) open = htmx_a_new_with_href("/decisions");

        if (!notice_in_scope(agent, scope))
            continue;

        htmx_element_add_class(HTMX_ELEMENT(open), "btn");
        htmx_node_set_text_content(HTMX_NODE(open), "Open Decisions");
        htmx_node_add_child(HTMX_NODE(items), HTMX_NODE(open));

        notice_row(list, notice_string(decision, "question", ""), agent,
                   "/decisions", NULL, FALSE, items);
        count++;
    }

    notice_section(view, "Decisions waiting", count, list);

    return count;
}

static guint
notice_grok(HtmxDiv *view, JsonObject *reply, const gchar *scope)
{
    JsonArray *jobs = notices_array(reply, "grok");
    g_autoptr(HtmxDiv) list = htmx_div_new();
    guint count = 0;
    guint i;

    for (i = 0; jobs != NULL && i < json_array_get_length(jobs); i++) {
        JsonObject *job = json_array_get_object_element(jobs, i);
        const gchar *agent = notice_string(job, "agent", NULL);
        const gchar *note = notice_string(job, "note", NULL);
        g_autofree gchar *line = NULL;
        g_autofree gchar *href = NULL;
        g_autofree gchar *escaped = NULL;
        g_autofree gchar *remove = NULL;
        g_autoptr(HtmxDiv) items = htmx_div_new();

        if (!notice_in_scope(agent, scope))
            continue;

        line = g_strdup_printf("%s · %s", notice_string(job, "bot", "?"),
                               notice_string(job, "state", "?"));
        href = clawt_web_agent_url(agent, CLAWT_PAGE_GROK);
        escaped = g_uri_escape_string(notice_string(job, "id", ""), NULL,
                                      FALSE);
        remove = g_strdup_printf("/grok/jobs/%s/remove", escaped);

        /* asked first, in the daemon's words for that job's state */
        clawt_web_add(items, clawt_web_post_button(
            "Remove", remove, "danger",
            notice_string(job, "remove_question",
                             "Remove this job from the Grok page?")));

        notice_row(list, line, note != NULL ? note : agent, href, NULL,
                   FALSE, items);
        count++;
    }

    notice_section(view, "Grok jobs needing attention", count, list);

    return count;
}

static guint
notice_alerts(HtmxDiv *view, JsonObject *reply, const gchar *scope,
              gint64 now_us)
{
    JsonArray *notices = notices_array(reply, "notices");
    g_autoptr(HtmxDiv) list = htmx_div_new();
    guint count = 0;
    guint i;

    for (i = 0; notices != NULL && i < json_array_get_length(notices); i++) {
        JsonObject *notice = json_array_get_object_element(notices, i);
        const gchar *agent = notice_string(notice, "agent", NULL);
        gboolean error = g_strcmp0(notice_string(notice, "tier", ""),
                                   "error") == 0;
        gboolean read = notice_bool(notice, "read", TRUE);
        g_autofree gchar *id = g_strdup_printf(
            "%" G_GINT64_FORMAT, notice_int(notice, "id", 0));
        g_autofree gchar *when = clawt_time_ago_label(
            notice_int(notice, "created_at", 0) * G_USEC_PER_SEC,
            now_us);
        g_autofree gchar *caption = g_strdup_printf(
            "%s%s%s · %s", agent != NULL ? agent : "",
            agent != NULL ? " · " : "", when,
            notice_string(notice, "source", ""));
        g_autofree gchar *dismiss = notice_action("/alerts/dismiss", "id",
                                                  id);
        g_autoptr(HtmxDiv) items = htmx_div_new();

        if (!notice_in_scope(agent, scope))
            continue;

        if (!read) {
            g_autofree gchar *mark = notice_action("/alerts/read", "id", id);

            clawt_web_add(items, clawt_web_post_button("Mark read", mark,
                                                       "default", NULL));
        }

        clawt_web_add(items, clawt_web_post_button("Dismiss", dismiss,
                                                   "default", NULL));

        if (agent != NULL && !notice_bool(notice, "muted", FALSE)) {
            g_autofree gchar *mute = notice_action("/alerts/mute", "agent",
                                                   agent);
            g_autofree gchar *words = clawt_agent_menu_mute_label(FALSE);

            clawt_web_add(items, clawt_web_post_button(words, mute,
                                                       "default", NULL));
        }

        notice_row(list, notice_string(notice, "title", ""), caption, NULL,
                   error ? "alert-error" : "alert-notice", !read, items);
        count++;
    }

    notice_section(view, "Alerts", count, list);

    return count;
}

HtmxElement *
clawt_web_notices_sections(JsonObject  *reply,
                           const gchar *agent,
                           gint64       now_us,
                           guint       *out_shown)
{
    g_autoptr(HtmxDiv) view = htmx_div_new();
    guint shown = 0;

    htmx_element_add_class(HTMX_ELEMENT(view), "notices");

    /*
     * By how much each wants somebody, as every client orders them: a
     * conversation waiting to be read, an agent waiting for an answer,
     * work stuck, and something that happened.
     */
    shown += notice_chats(view, reply, agent);
    shown += notice_decisions(view, reply, agent);
    shown += notice_grok(view, reply, agent);
    shown += notice_alerts(view, reply, agent, now_us);

    if (out_shown != NULL)
        *out_shown = shown;

    return HTMX_ELEMENT(g_steal_pointer(&view));
}

HtmxElement *
clawt_web_mark_all_read_button(guint total)
{
    g_autoptr(HtmxButton) button = NULL;

    if (total == 0)
        return NULL;

    button = clawt_web_post_button("Mark all as read", "/read-all",
                                   "default", NULL);
    htmx_element_add_class(HTMX_ELEMENT(button), "mark-all-read");

    return HTMX_ELEMENT(g_steal_pointer(&button));
}

HtmxForm *
clawt_web_form(const gchar *action)
{
    /*
     * htmx_form_new() and the attributes by hand, not
     * htmx_form_new_with_action(): that one lowercases the method into a
     * string it never frees, a leak per form rendered that LeakSanitizer
     * reports the first time a test draws one.  htmx-glib is a dependency
     * and is not patched from here.
     */
    g_autoptr(HtmxForm) form = htmx_form_new();

    if (action != NULL)
        htmx_element_set_attribute(HTMX_ELEMENT(form), "action", action);

    htmx_element_set_attribute(HTMX_ELEMENT(form), "method", "post");
    htmx_element_set_hx_post(HTMX_ELEMENT(form), action);
    htmx_element_set_hx_target(HTMX_ELEMENT(form), "body");
    htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap",
                               "innerHTML show:no-scroll");

    return (HtmxForm *)g_steal_pointer(&form);
}

HtmxInput *
clawt_web_hidden(const gchar *name, const gchar *value)
{
    g_autoptr(HtmxInput) input = htmx_input_new_hidden(name, value);

    return (HtmxInput *)g_steal_pointer(&input);
}

/* On a box whose value is never sent back to a page, not even refused. */
#define FORM_SECRET_ATTRIBUTE "data-secret"

HtmxDiv *
clawt_web_field(const gchar *label, const gchar *name, const gchar *value,
                const gchar *placeholder)
{
    g_autoptr(HtmxDiv) field = htmx_div_new();
    g_autoptr(HtmxLabel) tag = NULL;
    g_autoptr(HtmxInput) input = NULL;

    /*
     * A browser drops the line breaks from a single-line box, so a value
     * that has some gets one that keeps them.
     */
    if (value != NULL && strpbrk(value, "\r\n") != NULL)
        return clawt_web_textarea_field(label, name, value, 4);

    tag = htmx_label_new_with_text(label != NULL ? label : "");
    input = htmx_input_new_text(name);

    if (value != NULL)
        htmx_input_set_value(input, value);

    htmx_element_add_class(HTMX_ELEMENT(field), "field");
    htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(tag));

    if (placeholder != NULL)
        htmx_input_set_placeholder(input, placeholder);

    htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(input));

    return (HtmxDiv *)g_steal_pointer(&field);
}

HtmxDiv *
clawt_web_secret_field(const gchar *label, const gchar *name,
                       const gchar *placeholder)
{
    HtmxDiv *field = clawt_web_field(label, name, NULL, placeholder);
    GList *l;

    for (l = htmx_node_get_children(HTMX_NODE(field)); l != NULL; l = l->next)
        if (HTMX_IS_INPUT(l->data))
            htmx_element_set_attribute(HTMX_ELEMENT(l->data),
                                       FORM_SECRET_ATTRIBUTE, "true");

    return field;
}

HtmxDiv *
clawt_web_textarea_field(const gchar *label, const gchar *name,
                         const gchar *value, guint rows)
{
    g_autoptr(HtmxDiv) field = htmx_div_new();
    g_autoptr(HtmxLabel) tag = htmx_label_new_with_text(
        label != NULL ? label : "");
    g_autoptr(HtmxTextarea) area = htmx_textarea_new_with_name(name);
    g_autofree gchar *rows_text = g_strdup_printf("%u", rows);

    htmx_element_add_class(HTMX_ELEMENT(field), "field");
    htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(tag));

    htmx_element_set_attribute(HTMX_ELEMENT(area), "rows", rows_text);

    if (value != NULL) {
        g_autofree gchar *text = clawt_web_area_text(value);

        htmx_node_set_text_content(HTMX_NODE(area), text);
    }

    htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(area));

    return (HtmxDiv *)g_steal_pointer(&field);
}

/*
 * Whether a schema BOOLEAN is on in a reply the daemon just sent.
 *
 * Both spellings, because the daemon uses both and a reader that knows
 * only one is wrong silently.  `routine.list` and `trigger.list` walk
 * the schema and emit a real JSON boolean; `agent.show` stringifies its
 * whole settings map, so the same field arrives there as "true".
 *
 * Both editors read this with clawt_web_member() -- the *string* reader,
 * which returns its fallback for a node that is not a G_TYPE_STRING --
 * and compared the result to "true".  So every switch on the routine and
 * trigger editors rendered unticked however the routine was actually
 * configured, and since clawt_web_switch_field() posts a `__present`
 * marker whether or not the box is ticked, saving the form sent an
 * explicit false.  Opening a live routine to fix a typo in its
 * instructions and pressing Save turned it off, and the page it
 * re-rendered agreed, so nothing looked wrong.
 *
 * Returns: %TRUE when @key is present and on
 */
gboolean
clawt_web_schema_flag(JsonObject *object, const gchar *key)
{
    JsonNode *node;

    if (object == NULL || key == NULL || !json_object_has_member(object, key))
        return FALSE;

    node = json_object_get_member(object, key);

    if (!JSON_NODE_HOLDS_VALUE(node))
        return FALSE;

    if (json_node_get_value_type(node) == G_TYPE_BOOLEAN)
        return json_node_get_boolean(node);

    if (json_node_get_value_type(node) == G_TYPE_STRING)
        return g_strcmp0(json_node_get_string(node), "true") == 0;

    return FALSE;
}

HtmxDiv *
clawt_web_switch_field(const gchar *label, const gchar *name,
                       const gchar *subtitle, gboolean on)
{
    g_autoptr(HtmxDiv) field = htmx_div_new();
    g_autoptr(HtmxInput) input = htmx_input_new(HTMX_INPUT_CHECKBOX);
    g_autoptr(HtmxDiv) text = htmx_div_new();
    g_autoptr(HtmxLabel) tag = htmx_label_new_with_text(
        label != NULL ? label : "");

    htmx_element_add_class(HTMX_ELEMENT(field), "field-check");

    htmx_input_set_name(input, name);
    htmx_input_set_value(input, "true");
    htmx_element_set_id(HTMX_ELEMENT(input), name);

    if (on)
        htmx_element_set_attribute(HTMX_ELEMENT(input), "checked", "checked");

    htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(input));

    htmx_element_set_attribute(HTMX_ELEMENT(tag), "for", name);
    htmx_node_add_child(HTMX_NODE(text), HTMX_NODE(tag));

    if (subtitle != NULL) {
        g_autoptr(HtmxP) sub = htmx_p_new();

        htmx_element_add_class(HTMX_ELEMENT(sub), "check-sub");
        htmx_node_set_text_content(HTMX_NODE(sub), subtitle);
        htmx_node_add_child(HTMX_NODE(text), HTMX_NODE(sub));
    }

    htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(text));

    /*
     * An unticked checkbox posts nothing at all, so a form cannot tell
     * "off" from "the field was not on this page".  The hidden field
     * before it always posts, and the browser sends both when the box is
     * ticked -- the daemon takes the last, which is the checkbox.
     */
    {
        g_autoptr(HtmxDiv) wrap = htmx_div_new();
        g_autoptr(HtmxInput) marker = NULL;
        g_autofree gchar *marker_name = g_strdup_printf("%s__present", name);

        marker = htmx_input_new_hidden(marker_name, "1");
        htmx_node_add_child(HTMX_NODE(wrap), HTMX_NODE(marker));
        htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(wrap));
    }

    return (HtmxDiv *)g_steal_pointer(&field);
}

HtmxDiv *
clawt_web_select_field(const gchar *label, const gchar *name,
                       const gchar *const *values, const gchar *const *labels,
                       const gchar *current)
{
    g_autoptr(HtmxDiv) field = htmx_div_new();
    g_autoptr(HtmxLabel) tag = htmx_label_new_with_text(
        label != NULL ? label : "");
    g_autoptr(HtmxSelect) select = htmx_select_new_with_name(name);
    gboolean found = FALSE;
    guint i;

    htmx_element_add_class(HTMX_ELEMENT(field), "field");
    htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(tag));

    for (i = 0; values != NULL && values[i] != NULL; i++) {
        const gchar *text = (labels != NULL && labels[i] != NULL)
                            ? labels[i] : values[i];
        g_autoptr(HtmxOption) option = htmx_option_new_with_value(values[i],
                                                                 text);

        if (g_strcmp0(values[i], current) == 0) {
            htmx_element_set_attribute(HTMX_ELEMENT(option), "selected",
                                       "selected");
            found = TRUE;
        }

        htmx_node_add_child(HTMX_NODE(select), HTMX_NODE(option));
    }

    /*
     * A value the list does not have is added to it rather than dropped.
     * A select that cannot represent what is set opens showing its first
     * entry, and saving the form -- without anybody touching this control
     * -- writes that first entry back over whatever was there.
     */
    if (!found && current != NULL && *current != '\0') {
        g_autofree gchar *text = g_strdup_printf("%s (set by hand)", current);
        g_autoptr(HtmxOption) option = htmx_option_new_with_value(current,
                                                                 text);
        htmx_element_set_attribute(HTMX_ELEMENT(option), "selected",
                                   "selected");
        htmx_node_add_child(HTMX_NODE(select), HTMX_NODE(option));
    }

    htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(select));

    return (HtmxDiv *)g_steal_pointer(&field);
}


/* ── What a form showed, and what came back ──────────────────────── */

/*
 * A form about something that exists posts every control on it, whoever
 * touched which.  A handler that writes what arrived then writes back
 * what the page showed when it was drawn: a value changed elsewhere since
 * is undone, and one the control could not hold exactly is changed
 * (VENTURE #1023).  So such a form is tracked: beside each control goes a
 * digest of what the browser posts for it untouched, and a control whose
 * post matches is read as absent -- which every handler already takes as
 * "leave this alone".
 */

#define FORM_SHOWN_SUFFIX "__shown"
#define FORM_PRESENT_SUFFIX "__present"
#define FORM_REFUSED_KEY "clawt-web-form-refused"
#define FORM_GROUP_ATTRIBUTE "data-form-group"

typedef enum {
    CONTROL_NONE,   /* no name, or nothing a person fills in */
    CONTROL_TEXT,
    CONTROL_AREA,
    CONTROL_SELECT,
    CONTROL_CHECK
} ControlKind;

/* One control of a form, and where it hangs, so it can be replaced. */
typedef struct {
    ControlKind  kind;
    gchar       *name;
    HtmxNode    *node;      /* borrowed: the tree holds it */
    GList       *link;      /* its place in its parent's children */
    GPtrArray   *folds;     /* the <details> around it, borrowed */
} FormControl;

static void
form_control_free(FormControl *control)
{
    g_free(control->name);
    g_ptr_array_unref(control->folds);
    g_free(control);
}

static gchar *
node_attribute(HtmxNode *node, const gchar *name)
{
    GList *attributes = htmx_element_get_attributes(HTMX_ELEMENT(node));
    gchar *value = NULL;
    GList *l;

    for (l = attributes; l != NULL; l = l->next) {
        if (g_strcmp0(htmx_attribute_get_name(l->data), name) == 0) {
            const gchar *text = htmx_attribute_get_value(l->data);

            value = g_strdup(text != NULL ? text : "");
            break;
        }
    }

    g_list_free_full(attributes, (GDestroyNotify)htmx_attribute_free);

    return value;
}

static ControlKind
control_kind(HtmxNode *node)
{
    const gchar *tag = htmx_node_get_tag_name(node);
    g_autofree gchar *type = NULL;
    g_autofree gchar *secret = NULL;

    if (g_strcmp0(tag, "textarea") == 0)
        return CONTROL_AREA;

    if (g_strcmp0(tag, "select") == 0)
        return CONTROL_SELECT;

    if (g_strcmp0(tag, "input") != 0)
        return CONTROL_NONE;

    type = node_attribute(node, "type");
    secret = node_attribute(node, FORM_SECRET_ATTRIBUTE);

    if (g_strcmp0(type, "checkbox") == 0)
        return CONTROL_CHECK;

    /*
     * Not a password, nor a box for a secret: neither is ever drawn with
     * what was typed in it.  The rest are buttons, files and the form's
     * own hidden bookkeeping.
     */
    if (secret == NULL &&
        (type == NULL || g_strcmp0(type, "text") == 0 ||
         g_strcmp0(type, "number") == 0 || g_strcmp0(type, "search") == 0))
        return CONTROL_TEXT;

    return CONTROL_NONE;
}

static void
collect_controls(HtmxNode *node, GPtrArray *folds, GPtrArray *out)
{
    gboolean fold = g_strcmp0(htmx_node_get_tag_name(node), "details") == 0;
    GList *l;

    if (fold)
        g_ptr_array_add(folds, node);

    for (l = htmx_node_get_children(node); l != NULL; l = l->next) {
        ControlKind kind = control_kind(l->data);
        g_autofree gchar *name = NULL;
        FormControl *control;
        guint i;

        if (kind == CONTROL_NONE) {
            collect_controls(l->data, folds, out);
            continue;
        }

        name = node_attribute(l->data, "name");

        if (name == NULL || *name == '\0')
            continue;

        control = g_new0(FormControl, 1);
        control->kind = kind;
        control->name = (gchar *)g_steal_pointer(&name);
        control->node = l->data;
        control->link = l;
        control->folds = g_ptr_array_new();

        for (i = 0; i < folds->len; i++)
            g_ptr_array_add(control->folds, g_ptr_array_index(folds, i));

        g_ptr_array_add(out, control);
    }

    if (fold)
        g_ptr_array_remove_index(folds, folds->len - 1);
}

static GPtrArray *
form_controls(HtmxNode *form)
{
    GPtrArray *controls = g_ptr_array_new_with_free_func(
        (GDestroyNotify)form_control_free);
    g_autoptr(GPtrArray) folds = g_ptr_array_new();

    collect_controls(form, folds, controls);

    return controls;
}

/*
 * A copy of the element at @link without its @drop attribute, put in its
 * place.  An attribute can be set on a node and not taken off one, and
 * `checked` and `selected` count by being there, whatever they say.
 */
static HtmxNode *
replace_without(GList *link, const gchar *drop)
{
    HtmxNode *old = link->data;
    HtmxNode *copy = htmx_node_new(htmx_node_get_tag_name(old));
    const gchar *id = htmx_element_get_id(HTMX_ELEMENT(old));
    GList *attributes = htmx_element_get_attributes(HTMX_ELEMENT(old));
    GList *classes = htmx_element_get_classes(HTMX_ELEMENT(old));
    GList *l;

    for (l = attributes; l != NULL; l = l->next) {
        const gchar *name = htmx_attribute_get_name(l->data);

        if (g_strcmp0(name, drop) != 0)
            htmx_element_set_attribute(HTMX_ELEMENT(copy), name,
                                       htmx_attribute_get_value(l->data));
    }

    for (l = classes; l != NULL; l = l->next)
        htmx_element_add_class(HTMX_ELEMENT(copy), l->data);

    if (id != NULL)
        htmx_element_set_id(HTMX_ELEMENT(copy), id);

    htmx_node_set_text_content(copy, htmx_node_get_text_content(old));
    htmx_node_set_void_element(copy, htmx_node_is_void_element(old));

    g_list_free_full(attributes, (GDestroyNotify)htmx_attribute_free);
    g_list_free_full(classes, g_free);
    link->data = copy;
    g_object_unref(old);

    return copy;
}

/* What a single-line box keeps of @text: a browser drops the breaks. */
static gchar *
one_line(const gchar *text)
{
    GString *out = g_string_new(NULL);

    for (; text != NULL && *text != '\0'; text++) {
        if (*text != '\n' && *text != '\r')
            g_string_append_c(out, *text);
    }

    return g_string_free(out, FALSE);
}

/* A select posts its last selected option, or the first it can. */
static gchar *
select_value(HtmxNode *select)
{
    g_autofree gchar *first = NULL;
    g_autofree gchar *chosen = NULL;
    GList *l;

    for (l = htmx_node_get_children(select); l != NULL; l = l->next) {
        g_autofree gchar *value = node_attribute(l->data, "value");
        g_autofree gchar *selected = node_attribute(l->data, "selected");
        g_autofree gchar *disabled = node_attribute(l->data, "disabled");

        if (value == NULL)
            value = g_strdup(htmx_node_get_text_content(l->data));

        if (selected != NULL) {
            g_free(chosen);
            chosen = g_strdup(value);
        }

        if (first == NULL && disabled == NULL)
            first = g_strdup(value);
    }

    if (chosen != NULL)
        return (gchar *)g_steal_pointer(&chosen);

    return first != NULL ? (gchar *)g_steal_pointer(&first) : g_strdup("");
}

/* What the browser posts for @control when nobody touches it. */
static gchar *
control_value(const FormControl *control)
{
    switch (control->kind) {
    case CONTROL_TEXT: {
        g_autofree gchar *value = node_attribute(control->node, "value");
        g_autofree gchar *type = node_attribute(control->node, "type");
        g_autofree gchar *line = one_line(value);
        gchar *end = NULL;

        /* A number box is emptied of what is not a number. */
        if (g_strcmp0(type, "number") == 0) {
            g_ascii_strtod(line, &end);

            if (end == line || *end != '\0')
                return g_strdup("");
        }

        return (gchar *)g_steal_pointer(&line);
    }

    case CONTROL_AREA: {
        const gchar *text = htmx_node_get_text_content(control->node);
        g_autofree gchar *value = g_strdup(text != NULL ? text : "");

        clawt_web_unix_lines(value);

        /* The first line break after <textarea> belongs to the tag. */
        return g_strdup(*value == '\n' ? value + 1 : value);
    }

    case CONTROL_SELECT:
        return select_value(control->node);

    case CONTROL_CHECK: {
        g_autofree gchar *checked = node_attribute(control->node, "checked");

        return g_strdup(checked != NULL ? "true" : "false");
    }

    case CONTROL_NONE:
        break;
    }

    return g_strdup("");
}

gchar *
clawt_web_area_text(const gchar *text)
{
    return g_strconcat((*text == '\n' || *text == '\r') ? "\n" : "", text,
                       NULL);
}

static gchar *
form_digest(const gchar *value)
{
    g_autofree gchar *text = g_strdup(value != NULL ? value : "");
    g_autofree gchar *whole = NULL;

    clawt_web_unix_lines(text);
    whole = g_compute_checksum_for_string(G_CHECKSUM_SHA256, text, -1);

    /* Enough to tell two texts apart without doubling the page. */
    whole[16] = '\0';

    return (gchar *)g_steal_pointer(&whole);
}

HtmxInput *
clawt_web_form_shown(const gchar *name, const gchar *value)
{
    g_autofree gchar *marker = g_strconcat(name, FORM_SHOWN_SUFFIX, NULL);
    g_autofree gchar *digest = form_digest(value);

    return clawt_web_hidden(marker, digest);
}

void
clawt_web_form_track(HtmxForm *form)
{
    g_autoptr(GPtrArray) controls = NULL;
    guint i;

    g_return_if_fail(HTMX_IS_FORM(form));

    controls = form_controls(HTMX_NODE(form));

    for (i = 0; i < controls->len; i++) {
        const FormControl *control = g_ptr_array_index(controls, i);
        g_autofree gchar *value = control_value(control);

        clawt_web_add(form, clawt_web_form_shown(control->name, value));
    }
}

static const gchar *
posted_beside(HtmxRequest *request, const gchar *name, const gchar *suffix)
{
    g_autofree gchar *full = g_strconcat(name, suffix, NULL);

    return htmx_request_get_form_value(request, full);
}

/* What a tick box's post says, as clawt_web_form_flag() reads it. */
static const gchar *
box_value(const gchar *posted)
{
    return (g_strcmp0(posted, "true") == 0 || g_strcmp0(posted, "on") == 0 ||
            g_strcmp0(posted, "1") == 0) ? "true" : "false";
}

gboolean
clawt_web_form_moved(HtmxRequest *request, const gchar *name)
{
    const gchar *shown = posted_beside(request, name, FORM_SHOWN_SUFFIX);
    const gchar *value = htmx_request_get_form_value(request, name);
    g_autofree gchar *digest = NULL;

    if (shown == NULL)
        return TRUE;

    /* A box that is not ticked posts nothing, and that is its answer. */
    if (posted_beside(request, name, FORM_PRESENT_SUFFIX) != NULL)
        value = box_value(value);
    else if (value == NULL)
        return FALSE;

    digest = form_digest(value);

    return g_strcmp0(digest, shown) != 0;
}

/* The same place, however either side spelled it. */
static gboolean
same_place(const gchar *action, const gchar *path)
{
    g_autofree gchar *left = NULL;
    g_autofree gchar *right = NULL;

    if (action == NULL || path == NULL)
        return FALSE;

    left = g_uri_unescape_string(action, NULL);
    right = g_uri_unescape_string(path, NULL);

    return left != NULL && right != NULL && g_strcmp0(left, right) == 0;
}

/*
 * Whether the hidden fields under @node say what was posted.  Several
 * forms share an address -- one per card -- and those are what tells
 * them apart.
 */
static gboolean
hidden_match(HtmxNode *node, HtmxRequest *request)
{
    GList *l;

    for (l = htmx_node_get_children(node); l != NULL; l = l->next) {
        g_autofree gchar *type = node_attribute(l->data, "type");
        g_autofree gchar *name = node_attribute(l->data, "name");

        if (g_strcmp0(type, "hidden") == 0 && name != NULL &&
            !g_str_has_suffix(name, FORM_SHOWN_SUFFIX)) {
            g_autofree gchar *value = node_attribute(l->data, "value");

            if (g_strcmp0(value != NULL ? value : "",
                          htmx_request_get_form_value(request, name)) != 0)
                return FALSE;
        }

        if (!hidden_match(l->data, request))
            return FALSE;
    }

    return TRUE;
}

/*
 * Whether anything on @form was posted.  Two cards of one page can share
 * an address and each have a box of its own, with nothing hidden to tell
 * them apart by.
 */
static gboolean
controls_match(HtmxNode *form, HtmxRequest *request)
{
    g_autoptr(GPtrArray) controls = form_controls(form);
    guint i;

    for (i = 0; i < controls->len; i++) {
        const FormControl *control = g_ptr_array_index(controls, i);

        if (htmx_request_get_form_value(request, control->name) != NULL ||
            posted_beside(request, control->name, FORM_PRESENT_SUFFIX) != NULL)
            return TRUE;
    }

    return controls->len == 0;
}

/* The form under @node that @request posted, and the folds around it. */
static HtmxNode *
find_form(HtmxNode *node, HtmxRequest *request, GPtrArray *folds)
{
    const gchar *tag = htmx_node_get_tag_name(node);
    gboolean fold = g_strcmp0(tag, "details") == 0;
    GList *l;

    if (g_strcmp0(tag, "form") == 0) {
        g_autofree gchar *action = node_attribute(node, "action");

        return same_place(action, htmx_request_get_path(request)) &&
               hidden_match(node, request) &&
               controls_match(node, request) ? node : NULL;
    }

    if (fold)
        g_ptr_array_add(folds, node);

    for (l = htmx_node_get_children(node); l != NULL; l = l->next) {
        HtmxNode *found = find_form(l->data, request, folds);

        if (found != NULL)
            return found;
    }

    if (fold)
        g_ptr_array_remove_index(folds, folds->len - 1);

    return NULL;
}

static void
open_folds(GPtrArray *folds)
{
    guint i;

    for (i = 0; i < folds->len; i++)
        htmx_element_set_attribute(g_ptr_array_index(folds, i), "open",
                                   "open");
}

static void
select_option(HtmxNode *select, const gchar *value)
{
    gboolean found = FALSE;
    GList *l;

    for (l = htmx_node_get_children(select); l != NULL; l = l->next) {
        g_autofree gchar *selected = node_attribute(l->data, "selected");
        g_autofree gchar *own = NULL;
        HtmxNode *option = l->data;

        if (selected != NULL)
            option = replace_without(l, "selected");

        own = node_attribute(option, "value");

        if (!found && g_strcmp0(own != NULL
                                ? own : htmx_node_get_text_content(option),
                                value) == 0) {
            htmx_element_set_attribute(HTMX_ELEMENT(option), "selected",
                                       "selected");
            found = TRUE;
        }
    }

    if (!found) {
        g_autoptr(HtmxOption) option = htmx_option_new_with_value(value,
                                                                 value);

        htmx_option_set_selected(option, TRUE);
        htmx_node_add_child(select, HTMX_NODE(option));
    }
}

/* Puts @value in @control.  Its node may be another one afterwards. */
static void
refill(const FormControl *control, const gchar *value)
{
    switch (control->kind) {
    case CONTROL_TEXT:
        htmx_element_set_attribute(HTMX_ELEMENT(control->node), "value",
                                   value);
        break;

    case CONTROL_AREA: {
        g_autofree gchar *text = clawt_web_area_text(value);

        htmx_node_set_text_content(control->node, text);
        break;
    }

    case CONTROL_SELECT:
        select_option(control->node, value);
        break;

    case CONTROL_CHECK:
        if (g_strcmp0(value, "true") == 0)
            htmx_element_set_attribute(HTMX_ELEMENT(control->node),
                                       "checked", "checked");
        else
            replace_without(control->link, "checked");
        break;

    case CONTROL_NONE:
        break;
    }
}

void
clawt_web_form_refuse(HtmxRequest *request)
{
    if (request != NULL)
        g_object_set_data(G_OBJECT(request), FORM_REFUSED_KEY,
                          GINT_TO_POINTER(TRUE));
}

/*
 * A refused form comes back with what was typed in it.  The page is drawn
 * from what is saved, so everything a person had filled in was gone with
 * the refusal that asked them to change one field of it.
 */
static void
restore_refused_form(HtmxElement *body, HtmxRequest *request)
{
    g_autoptr(GPtrArray) folds = NULL;
    g_autoptr(GPtrArray) controls = NULL;
    HtmxNode *form;
    guint i;

    if (body == NULL || request == NULL ||
        g_object_get_data(G_OBJECT(request), FORM_REFUSED_KEY) == NULL)
        return;

    folds = g_ptr_array_new();
    form = find_form(HTMX_NODE(body), request, folds);

    if (form == NULL)
        return;

    open_folds(folds);
    controls = form_controls(form);

    for (i = 0; i < controls->len; i++) {
        const FormControl *control = g_ptr_array_index(controls, i);
        const gchar *value = htmx_request_get_form_value(request,
                                                         control->name);

        /* One nobody touched is drawn as it is now, not as it was. */
        if (!clawt_web_form_moved(request, control->name))
            continue;

        if (control->kind == CONTROL_CHECK) {
            if (value == NULL && posted_beside(request, control->name,
                                               FORM_PRESENT_SUFFIX) == NULL)
                continue;

            value = box_value(value);
        }

        if (value == NULL)
            continue;

        refill(control, value);
        open_folds(control->folds);
    }
}

void
clawt_web_form_group(HtmxNode *node, const gchar *group)
{
    g_autoptr(GPtrArray) controls = form_controls(node);
    guint i;

    for (i = 0; i < controls->len; i++) {
        const FormControl *control = g_ptr_array_index(controls, i);

        htmx_element_set_attribute(HTMX_ELEMENT(control->node),
                                   FORM_GROUP_ATTRIBUTE, group);
    }
}

/* The settings made of several controls that had one of them moved. */
static GHashTable *
moved_groups(GPtrArray *controls, HtmxRequest *request)
{
    GHashTable *groups = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    guint i;

    for (i = 0; i < controls->len; i++) {
        const FormControl *control = g_ptr_array_index(controls, i);
        gchar *group = node_attribute(control->node, FORM_GROUP_ATTRIBUTE);

        if (group != NULL && clawt_web_form_moved(request, control->name))
            g_hash_table_add(groups, group);
        else
            g_free(group);
    }

    return groups;
}

gchar *
clawt_web_form_stale(HtmxRequest *request, HtmxElement *fresh)
{
    g_autoptr(HtmxElement) owned = fresh;
    g_autoptr(GPtrArray) folds = g_ptr_array_new();
    g_autoptr(GPtrArray) controls = NULL;
    g_autoptr(GHashTable) groups = NULL;
    g_autoptr(GString) names = g_string_new(NULL);
    HtmxNode *form = find_form(HTMX_NODE(fresh), request, folds);
    guint i;

    if (form == NULL)
        return NULL;

    controls = form_controls(form);
    groups = moved_groups(controls, request);

    for (i = 0; i < controls->len; i++) {
        const FormControl *control = g_ptr_array_index(controls, i);
        g_autofree gchar *group = node_attribute(control->node,
                                                 FORM_GROUP_ATTRIBUTE);
        const gchar *shown = posted_beside(request, control->name,
                                           FORM_SHOWN_SUFFIX);
        const gchar *posted = htmx_request_get_form_value(request,
                                                          control->name);
        g_autofree gchar *now = control_value(control);
        g_autofree gchar *now_digest = form_digest(now);
        g_autofree gchar *posted_digest = NULL;
        g_autofree gchar *line = NULL;
        g_autofree gchar *start = NULL;
        const gchar *title = strchr(control->name, ':');

        if (shown == NULL ||
            (!clawt_web_form_moved(request, control->name) &&
             (group == NULL || !g_hash_table_contains(groups, group))))
            continue;

        if (control->kind == CONTROL_CHECK)
            posted = box_value(posted);

        posted_digest = form_digest(posted);

        /* Not changed since, or changed to the very thing typed here. */
        if (g_strcmp0(now_digest, shown) == 0 ||
            g_strcmp0(now_digest, posted_digest) == 0)
            continue;

        line = one_line(now);
        start = g_utf8_substring(line, 0,
                                 MIN(g_utf8_strlen(line, -1), 80));
        g_string_append_printf(names, "%s%s", names->len > 0 ? ", " : "",
                               title != NULL ? title + 1 : control->name);

        if (*start == '\0')
            g_string_append(names, " (now empty)");
        else
            g_string_append_printf(names, " (now \"%s\"%s)", start,
                                   strlen(start) < strlen(line) ? "..."
                                                                : "");
    }

    if (names->len == 0)
        return NULL;

    return g_strdup_printf(
        "Not saved: this was changed somewhere else after you opened the "
        "page: %s. What you typed is still in the form; save again to "
        "replace the new value.", names->str);
}

gchar *
clawt_web_partly_saved(const gchar *refusal, GPtrArray *saved)
{
    g_autoptr(GString) text = g_string_new(refusal);
    guint i;

    if (saved->len == 0)
        return g_strdup(text->str);

    g_string_append(text, "\nSaved before that: ");

    for (i = 0; i < saved->len; i++)
        g_string_append_printf(text, "%s%s", i > 0 ? ", " : "",
                               (const gchar *)g_ptr_array_index(saved, i));

    g_string_append(text, ". Nothing after it was saved.");

    return g_strdup(text->str);
}

/* ── The fallback editor ─────────────────────────────────────────── */

/*
 * The providers an agent can run on, from a model.list reply, and
 * @current whatever it is (clawt_web_select_field() adds a value its
 * list does not have rather than replacing it).  A provider with no
 * `agent` member is an older daemon's, and kept: an empty list is a
 * worse failure than one entry the daemon refuses.
 */
static void
fallback_providers(JsonObject *catalog, GPtrArray *ids, GPtrArray *labels)
{
    JsonArray *providers = array_member(catalog, "providers");
    guint i;

    for (i = 0; providers != NULL && i < json_array_get_length(providers); i++) {
        JsonObject *provider = json_array_get_object_element(providers, i);
        const gchar *id = clawt_ipc_payload_string(provider, "id");
        const gchar *label = clawt_ipc_payload_string(provider, "label");

        if (id == NULL ||
            (json_object_has_member(provider, "agent") &&
             !clawt_ipc_payload_boolean(provider, "agent", TRUE)))
            continue;

        g_ptr_array_add(ids, g_strdup(id));
        g_ptr_array_add(labels, g_strdup(label != NULL ? label : id));
    }

    g_ptr_array_add(ids, NULL);
    g_ptr_array_add(labels, NULL);
}

/*
 * One <datalist> of a provider's catalogue models, so the model is a
 * text field that suggests rather than a select that forbids: the
 * catalogue is curated and goes stale, and every model picker in every
 * client also takes a name typed by hand.  @provider NULL lists every
 * agent provider's models, for the new entry, whose provider is not
 * chosen until it is posted.
 */
static HtmxDatalist *
fallback_models(JsonObject *catalog, const gchar *provider, const gchar *id)
{
    g_autoptr(HtmxDatalist) list = htmx_datalist_new_with_id(id);
    g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
    JsonArray *providers = array_member(catalog, "providers");
    guint i;

    for (i = 0; providers != NULL && i < json_array_get_length(providers); i++) {
        JsonObject *object = json_array_get_object_element(providers, i);
        JsonArray *models = array_member(object, "models");
        guint m;

        if (provider != NULL
            ? g_strcmp0(clawt_ipc_payload_string(object, "id"), provider) != 0
            : (json_object_has_member(object, "agent") &&
               !clawt_ipc_payload_boolean(object, "agent", TRUE)))
            continue;

        for (m = 0; models != NULL && m < json_array_get_length(models); m++) {
            JsonObject *model = json_array_get_object_element(models, m);
            const gchar *model_id = clawt_ipc_payload_string(model, "id");
            const gchar *label = clawt_ipc_payload_string(model, "label");
            g_autoptr(HtmxOption) option = NULL;

            if (model_id == NULL || g_hash_table_contains(seen, model_id))
                continue;

            g_hash_table_add(seen, (gpointer)model_id);
            option = htmx_option_new_with_value(model_id,
                                                label != NULL ? label : model_id);
            htmx_node_add_child(HTMX_NODE(list), HTMX_NODE(option));
        }
    }

    return (HtmxDatalist *)g_steal_pointer(&list);
}

/*
 * The logins an entry for @provider may name: the CLI's own, the
 * accounts whose provider is that CLI (clawt_model_fallback_account_fits(),
 * the rule every client's picker asks), and @current whatever it is.
 * @provider NULL is the new entry: every account, each saying which CLI
 * it is a login for.
 */
static void
fallback_accounts(JsonObject *accounts, const gchar *provider,
                  const gchar *current, GPtrArray *ids, GPtrArray *labels)
{
    JsonArray *list = array_member(accounts, "accounts");
    guint i;

    g_ptr_array_add(ids, g_strdup(""));
    g_ptr_array_add(labels, g_strdup("The CLI's own login"));

    for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
        JsonObject *account = json_array_get_object_element(list, i);
        const gchar *id = clawt_ipc_payload_string(account, "id");
        const gchar *cli = clawt_ipc_payload_string(account, "provider");
        const gchar *description = clawt_ipc_payload_string(account,
                                                            "description");
        gboolean fits = provider == NULL ||
                        clawt_model_fallback_account_fits(cli, provider);

        if (id == NULL || (!fits && g_strcmp0(id, current) != 0))
            continue;

        g_ptr_array_add(ids, g_strdup(id));
        g_ptr_array_add(labels, g_strdup_printf(
            "%s%s%s%s%s%s", id,
            description != NULL ? " -- " : "",
            description != NULL ? description : "",
            provider == NULL ? " (" : "",
            provider == NULL ? (cli != NULL ? cli : "?") : "",
            provider == NULL ? ")"
                             : (fits ? "" : " (a login for another CLI)")));
    }

    g_ptr_array_add(ids, NULL);
    g_ptr_array_add(labels, NULL);
}

/* A submit button that posts which edit it is, as `op`. */
static HtmxButton *
fallback_op_button(const gchar *label, const gchar *variant, const gchar *op,
                   gboolean enabled)
{
    g_autoptr(HtmxButton) button = clawt_web_button(label, variant);

    htmx_element_set_attribute(HTMX_ELEMENT(button), "type", "submit");
    htmx_element_set_attribute(HTMX_ELEMENT(button), "name", "op");
    htmx_element_set_attribute(HTMX_ELEMENT(button), "value", op);

    if (!enabled)
        htmx_element_set_attribute(HTMX_ELEMENT(button), "disabled",
                                   "disabled");

    return (HtmxButton *)g_steal_pointer(&button);
}

/* The model field: a text box suggesting from @list_id. */
static HtmxDiv *
fallback_model_field(const gchar *name, const gchar *value,
                     const gchar *list_id)
{
    g_autoptr(HtmxDiv) field = htmx_div_new();
    g_autoptr(HtmxLabel) tag = htmx_label_new_with_text("model");
    g_autoptr(HtmxInput) input = htmx_input_new_text(name);

    htmx_element_add_class(HTMX_ELEMENT(field), "field");
    htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(tag));

    if (value != NULL)
        htmx_input_set_value(input, value);

    htmx_input_set_placeholder(input, "pick or type a model name");
    htmx_element_set_attribute(HTMX_ELEMENT(input), "list", list_id);
    htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(input));

    return (HtmxDiv *)g_steal_pointer(&field);
}

HtmxDiv *
clawt_web_fallback_card(const gchar *agent_id, const gchar *spelled,
                        const gchar *own_provider, JsonObject *catalog,
                        JsonObject *accounts)
{
    g_autoptr(HtmxDiv) card = clawt_web_card(
        "Fallbacks",
        "Where this agent's conversations continue, in this order, when its "
        "own backend hits a usage limit, a rate limit, a sign-out or an "
        "outage. It comes back at the reset. A different CLI or login starts "
        "a fresh conversation; another sign-in to the same subscription is "
        "refused. Each button here saves the list.");
    HtmxElement *body = clawt_web_card_body(card);
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) list = clawt_model_fallback_parse_list(spelled, &error);
    g_autoptr(GPtrArray) provider_ids = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) provider_labels = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GHashTable) lists = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                        g_free, g_free);
    g_autofree gchar *escaped = g_uri_escape_string(agent_id != NULL ? agent_id
                                                                     : "",
                                                    NULL, FALSE);
    g_autofree gchar *action = g_strdup_printf("/a/%s/fallbacks", escaped);
    g_autoptr(HtmxForm) form = NULL;
    g_autofree gchar *count = NULL;
    guint i;

    /*
     * A list this page cannot show is not offered for editing: an empty
     * form saved back would write the empty list over the real one.
     */
    if (list == NULL) {
        g_autoptr(HtmxDiv) notice = htmx_div_new();
        g_autofree gchar *why = g_strdup_printf(
            "%s. Fix it in clawtilla.yaml or with `clawtilla agent set`; this "
            "page will not save over a list it cannot show.", error->message);

        htmx_element_add_class(HTMX_ELEMENT(notice), "notice");
        htmx_element_add_class(HTMX_ELEMENT(notice), "notice-bad");
        htmx_node_set_text_content(HTMX_NODE(notice), why);
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(notice));

        return (HtmxDiv *)g_steal_pointer(&card);
    }

    fallback_providers(catalog, provider_ids, provider_labels);
    form = clawt_web_form(action);

    if (list->len == 0)
        clawt_web_add(form, clawt_web_text(
            "No fallbacks: at a limit this agent waits for the reset.",
            "small muted"));

    for (i = 0; i < list->len; i++) {
        ClawtModelFallback *entry = g_ptr_array_index(list, i);
        g_autoptr(HtmxDiv) row = htmx_div_new();
        g_autoptr(HtmxDiv) buttons = htmx_div_new();
        g_autoptr(GPtrArray) account_ids = g_ptr_array_new_with_free_func(g_free);
        g_autoptr(GPtrArray) account_labels =
            g_ptr_array_new_with_free_func(g_free);
        g_autofree gchar *heading = g_strdup_printf("Fallback %u", i + 1);
        g_autofree gchar *provider_name = g_strdup_printf("fb_provider_%u", i);
        g_autofree gchar *model_name = g_strdup_printf("fb_model_%u", i);
        g_autofree gchar *account_name = g_strdup_printf("fb_account_%u", i);
        g_autofree gchar *up = g_strdup_printf("up:%u", i);
        g_autofree gchar *down = g_strdup_printf("down:%u", i);
        g_autofree gchar *remove = g_strdup_printf("remove:%u", i);
        const gchar *list_id = g_hash_table_lookup(lists, entry->provider);

        /* One datalist per provider, however many entries use it. */
        if (list_id == NULL) {
            gchar *id = g_strdup_printf("fallback-models-%u",
                                        g_hash_table_size(lists));

            g_hash_table_insert(lists, g_strdup(entry->provider), id);
            clawt_web_add(form, fallback_models(catalog, entry->provider, id));
            list_id = id;
        }

        fallback_accounts(accounts, entry->provider, entry->account,
                          account_ids, account_labels);

        htmx_element_add_class(HTMX_ELEMENT(row), "fallback-entry");
        clawt_web_add(row, clawt_web_text(heading, "small"));
        clawt_web_add(row, clawt_web_select_field(
            "provider", provider_name,
            (const gchar *const *)provider_ids->pdata,
            (const gchar *const *)provider_labels->pdata, entry->provider));
        clawt_web_add(row, fallback_model_field(model_name, entry->model,
                                                list_id));
        clawt_web_add(row, clawt_web_select_field(
            "account", account_name,
            (const gchar *const *)account_ids->pdata,
            (const gchar *const *)account_labels->pdata,
            entry->account != NULL ? entry->account : ""));

        htmx_element_add_class(HTMX_ELEMENT(buttons), "btn-row");
        clawt_web_add(buttons, fallback_op_button("Earlier", "default", up,
                                                  i > 0));
        clawt_web_add(buttons, fallback_op_button("Later", "default", down,
                                                  i + 1 < list->len));
        clawt_web_add(buttons, fallback_op_button("Remove", "danger", remove,
                                                  TRUE));
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(buttons));
        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
    }

    count = g_strdup_printf("%u", list->len);
    clawt_web_add(form, clawt_web_hidden("fb_count", count));

    /* The list this page edits, for a save to notice it is another now. */
    {
        g_autofree gchar *was = clawt_model_fallback_list_to_string(list);

        clawt_web_add(form, clawt_web_hidden("fallbacks__shown",
                                             was != NULL ? was : ""));
    }

    if (list->len > 0) {
        g_autoptr(HtmxDiv) row = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
        clawt_web_add(row, fallback_op_button("Save fallbacks", "primary",
                                              "save", TRUE));
        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
    }

    /*
     * The entry to add, starting from the agent's own provider: the
     * commonest fallback is a smaller model on the same CLI, or the same
     * model on another login.
     */
    {
        g_autoptr(HtmxDiv) row = htmx_div_new();
        g_autoptr(HtmxDiv) buttons = htmx_div_new();
        g_autoptr(GPtrArray) account_ids = g_ptr_array_new_with_free_func(g_free);
        g_autoptr(GPtrArray) account_labels =
            g_ptr_array_new_with_free_func(g_free);

        fallback_accounts(accounts, NULL, NULL, account_ids, account_labels);

        htmx_element_add_class(HTMX_ELEMENT(row), "fallback-entry");
        clawt_web_add(row, clawt_web_text("Add a fallback", "small"));
        clawt_web_add(row, fallback_models(catalog, NULL,
                                           "fallback-models-new"));
        clawt_web_add(row, clawt_web_select_field(
            "provider", "fb_new_provider",
            (const gchar *const *)provider_ids->pdata,
            (const gchar *const *)provider_labels->pdata, own_provider));
        clawt_web_add(row, fallback_model_field("fb_new_model", NULL,
                                                "fallback-models-new"));
        clawt_web_add(row, clawt_web_select_field(
            "account", "fb_new_account",
            (const gchar *const *)account_ids->pdata,
            (const gchar *const *)account_labels->pdata, ""));

        htmx_element_add_class(HTMX_ELEMENT(buttons), "btn-row");
        clawt_web_add(buttons, fallback_op_button("Add", "default", "add",
                                                  TRUE));
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(buttons));
        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
    }

    htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));

    return (HtmxDiv *)g_steal_pointer(&card);
}

/* ── What this browser looks like ────────────────────────────────── */

void
clawt_web_look_free(ClawtWebLook *self)
{
    if (self == NULL)
        return;

    g_free(self->theme);
    g_free(self->font);
    g_free(self->mono);
    g_strfreev(self->fed_filter);
    g_free(self);
}

/*
 * One cookie's value, or NULL.
 *
 * Read by hand rather than through a parser because there is one header
 * and five names; what matters is matching a whole name, so that
 * "clawt_font_size" is not found when looking for "clawt_font".
 */
static gchar *
cookie_value(const gchar *header, const gchar *name)
{
    g_auto(GStrv) parts = NULL;
    gsize i;

    if (header == NULL)
        return NULL;

    parts = g_strsplit(header, ";", -1);

    for (i = 0; parts[i] != NULL; i++) {
        g_autofree gchar *pair = g_strdup(parts[i]);
        const gchar *equals;

        g_strstrip(pair);
        equals = strchr(pair, '=');

        if (equals == NULL)
            continue;

        if (strncmp(pair, name, (gsize)(equals - pair)) != 0 ||
            strlen(name) != (gsize)(equals - pair))
            continue;

        return g_uri_unescape_string(equals + 1, NULL);
    }

    return NULL;
}

/*
 * Whether `clawt_agent_desc` says to keep descriptions off the rows.
 *
 * Its own function so a test can reach the decision: building a
 * request that carries a Cookie header needs a SoupServerMessage,
 * which is not something a test can make, and the interesting half of
 * this is not the header parsing -- it is what an unreadable value
 * means.
 *
 * Absent is "show", which the zeroed field already says.  Only an
 * explicit "0" turns them off, so a cookie somebody has mangled leaves
 * the list as it has always been rather than silently emptying every
 * row of its description -- which would read as the descriptions being
 * gone rather than as a preference that did not survive.
 */
static gboolean
descriptions_hidden(const gchar *cookie)
{
    return cookie != NULL && g_strcmp0(cookie, "0") == 0;
}

gchar **
clawt_web_fed_filter_parse(gchar *value)
{
    g_autofree gchar *owned = value;
    g_autoptr(GPtrArray) terms = NULL;
    g_auto(GStrv) parts = NULL;
    guint i;

    if (owned == NULL || *owned == '\0')
        return NULL;

    /*
     * A tab between terms: an owner may have a space in their name, and
     * the cookie is escaped on the way out, so the tab costs nothing.
     * Capped, because a cookie is the browser's to send and a sidebar
     * render should not cost what somebody pasted into it.
     */
    parts = g_strsplit(owned, "\t", 64);
    terms = g_ptr_array_new_with_free_func(g_free);
    for (i = 0; parts[i] != NULL; i++)
        if (*parts[i] != '\0' && strlen(parts[i]) <= 200
            && g_utf8_validate(parts[i], -1, NULL))
            g_ptr_array_add(terms, g_strdup(parts[i]));
    if (terms->len == 0)
        return NULL;
    g_ptr_array_add(terms, NULL);
    return (gchar **)g_ptr_array_free(g_steal_pointer(&terms), FALSE);
}

gchar *
clawt_web_fed_filter_toggle(gchar       **terms,
                            const gchar  *term)
{
    g_autoptr(GString) out = g_string_new(NULL);
    gboolean found = FALSE;
    guint i;

    for (i = 0; terms != NULL && terms[i] != NULL; i++) {
        if (g_strcmp0(terms[i], term) == 0) {
            found = TRUE;
            continue;
        }
        if (out->len > 0)
            g_string_append_c(out, '\t');
        g_string_append(out, terms[i]);
    }
    if (!found && term != NULL && *term != '\0') {
        if (out->len > 0)
            g_string_append_c(out, '\t');
        g_string_append(out, term);
    }
    return g_string_free(g_steal_pointer(&out), FALSE);
}

ClawtWebLook *
clawt_web_look_from_request(HtmxRequest *request)
{
    ClawtWebLook *look = g_new0(ClawtWebLook, 1);
    const gchar *cookies = NULL;

    /*
     * Off the SoupServerMessage rather than htmx_request_get_headers(),
     * which is the parsed HX-* set. A request built by
     * htmx_request_new_for_path() has no message, and then every field
     * stays zeroed -- which is "defer", and correct.
     */
    if (request != NULL) {
        SoupServerMessage *message = htmx_request_get_message(request);

        if (message != NULL)
            cookies = soup_message_headers_get_one(
                soup_server_message_get_request_headers(message), "Cookie");
    }

    look->theme = cookie_value(cookies, "clawt_theme");
    look->font = cookie_value(cookies, "clawt_font");
    look->mono = cookie_value(cookies, "clawt_mono");

    {
        g_autofree gchar *size = cookie_value(cookies, "clawt_font_size");
        g_autofree gchar *mono_size = cookie_value(cookies,
                                                   "clawt_mono_size");

        look->font_size = (size != NULL)
                          ? (gint)g_ascii_strtoll(size, NULL, 10) : 0;
        look->mono_size = (mono_size != NULL)
                          ? (gint)g_ascii_strtoll(mono_size, NULL, 10) : 0;
    }

    {
        g_autofree gchar *measure = cookie_value(cookies, "clawt_measure");
        g_autofree gchar *run_gap = cookie_value(cookies, "clawt_run_gap");

        /*
         * Through the library's own reader, so a spelling the GTK
         * client's appearance file accepts is a spelling this cookie
         * accepts.  A cookie is edited as easily as a config file, and
         * two readers of one format is how one of them comes to take a
         * value the other silently drops.
         */
        clawt_measure_parse(measure, &look->measure_unit, &look->measure);

        look->run_gap = (run_gap != NULL)
                        ? (gint)g_ascii_strtoll(run_gap, NULL, 10) : 0;
    }

    {
        g_autofree gchar *descriptions =
            cookie_value(cookies, "clawt_agent_desc");

        look->hide_descriptions = descriptions_hidden(descriptions);
    }

    {
        g_autofree gchar *faces = cookie_value(cookies, "clawt_faces");

        /* only a "0" stops them, as with descriptions: a typo moves */
        look->still_faces = (faces != NULL && g_strcmp0(faces, "0") == 0);
    }

    look->fed_filter = clawt_web_fed_filter_parse(
        cookie_value(cookies, CLAWT_WEB_FED_FILTER_COOKIE));

    return look;
}

/*
 * A font family fit to put inside a CSS declaration.
 *
 * Sanitised rather than escaped, and by an allowlist rather than a
 * denylist. CSS string escapes are their own small language and there is
 * nothing in a font name to preserve, so the safe move is to keep only
 * what a family can legitimately contain and drop the rest.
 *
 * A denylist was the first attempt and was already wrong: it stopped a
 * quote closing the string but let a slash-star through, which opens a
 * CSS comment and swallows the rest of the sheet. (Spelled out rather
 * than written, because a comment-opener inside a C comment is its own
 * warning.)
 */
static gchar *
sanitise_family(const gchar *family)
{
    g_autoptr(GString) out = NULL;
    const gchar *p;

    if (family == NULL)
        return NULL;

    out = g_string_new(NULL);

    for (p = family; *p != '\0'; p++) {
        if (!g_ascii_isalnum(*p) && strchr(" -_.,", *p) == NULL)
            continue;

        g_string_append_c(out, *p);
    }

    g_strstrip(out->str);

    if (out->str[0] == '\0')
        return NULL;

    return g_strdup(out->str);
}

gchar *
clawt_web_look_css(const ClawtWebLook *look)
{
    g_autoptr(GString) css = g_string_new(NULL);
    g_autofree gchar *family = NULL;
    g_autofree gchar *mono = NULL;

    if (look == NULL)
        return g_strdup("");

    family = sanitise_family(look->font);
    mono = sanitise_family(look->mono);

    /*
     * Nothing at all is emitted for an unset field, rather than a rule
     * naming what the browser would have used anyway. The two look
     * identical and diverge for ever afterwards.
     */
    if (family != NULL)
        g_string_append_printf(css, "--sans:\"%s\",system-ui,sans-serif;",
                               family);

    if (mono != NULL)
        g_string_append_printf(css, "--mono:\"%s\",ui-monospace,monospace;",
                               mono);

    if (look->font_size >= 8 && look->font_size <= 32)
        g_string_append_printf(css, "--font-size:%dpx;", look->font_size);

    if (look->mono_size >= 8 && look->mono_size <= 32)
        g_string_append_printf(css, "--mono-size:%dpx;", look->mono_size);

    /*
     * The column and the run gap, rendered by the library rather than
     * by this client's own idea of the units -- a cookie is edited as
     * easily as a config file, and two clients disagreeing about what
     * is allowed is the drift `make parity` exists for.
     *
     * The unit survives all the way into the declaration: a percentage
     * stays a percentage so the column keeps following the window, and
     * a character count stays `ch` so it keeps following the font.
     * Resolving either to pixels here would freeze it at whatever the
     * browser happened to be when the page was served.
     */
    {
        g_autofree gchar *measure = clawt_measure_to_css(
            look->measure_unit, look->measure, "var(--chat-gutter)");

        if (measure != NULL)
            g_string_append_printf(css, "--chat-measure:%s;", measure);
    }

    if (look->run_gap > 0 &&
        look->run_gap <= CLAWT_APPEARANCE_MAX_RUN_SPACING)
        g_string_append_printf(css, "--chat-run-gap:%dpx;", look->run_gap);

    /*
     * Still faces: a variable the page-head script reads before moving
     * any eyes, and a rule that stops the blink -- in the sheet, so a
     * face swapped in later by htmx is still at once.
     */
    if (look->still_faces) {
        g_string_append(css, "--face-motion:0;");

        return g_strdup_printf(
            ":root{%s}.face .face-eye{animation:none!important}"
            ".face .face-eyes{transform:none!important}", css->str);
    }

    if (css->len == 0)
        return g_strdup("");

    return g_strdup_printf(":root{%s}", css->str);
}

/*
 * The CSS of a palette this reader has chosen, when it came from a file.
 *
 * Built through ClawtAppearance rather than by reading the directory
 * here, so the discovery, the header parsing and the "an unknown nick
 * follows the system" rule are the library's single answer -- two
 * readers of a palette directory would differ exactly once, on the file
 * nobody looked at.
 *
 * Returns: (transfer full): the sheet, or "" for a built-in scheme
 */
static gchar *
clawt_web_palette_css(const ClawtWebLook *look)
{
    g_autoptr(ClawtAppearance) appearance = NULL;

    if (look == NULL || look->theme == NULL)
        return g_strdup("");

    appearance = clawt_appearance_new();
    clawt_appearance_set_scheme(appearance, look->theme);

    /*
     * A built-in scheme is already in the stylesheet, so anything this
     * emits for one would be a second definition of the same colours.
     */
    if (g_strcmp0(clawt_appearance_get_scheme(appearance), look->theme) != 0)
        return g_strdup("");

    if (clawt_appearance_get_palette_css(appearance) == NULL)
        return g_strdup("");

    return g_strdup(clawt_appearance_get_palette_css(appearance));
}

/* ── The document ────────────────────────────────────────────────── */

/*
 * The <head>, the frame and the scripts.
 *
 * HtmxBuilder rather than typed elements, which is htmx-glib's own rule:
 * the document wrapper, inline style and script are the three things the
 * element classes deliberately do not model.
 */
static void
open_document(HtmxBuilder *builder, const gchar *title,
              const ClawtWebLook *look)
{
    htmx_builder_doctype(builder);
    htmx_builder_begin(builder, "html");
    htmx_builder_attr(builder, "lang", "en");

    htmx_builder_begin(builder, "head");

    htmx_builder_begin_void(builder, "meta");
    htmx_builder_attr(builder, "charset", "utf-8");
    htmx_builder_end_void(builder);

    htmx_builder_begin_void(builder, "meta");
    htmx_builder_attr(builder, "name", "viewport");
    htmx_builder_attr(builder, "content",
                      "width=device-width, initial-scale=1");
    htmx_builder_end_void(builder);

    htmx_builder_begin(builder, "title");
    htmx_builder_text(builder, title);
    htmx_builder_end(builder);

    /*
     * Installable: the manifest and its icons, all served by this
     * binary (the icons from data/web, vendored), so adding the page to
     * a phone's home screen or as a desktop app fetches nothing from
     * anywhere else.
     *
     * `use-credentials` because a manifest is fetched *without* cookies
     * by default.  On the loopback or a tailnet that changes nothing,
     * but behind a proxy that asks for a login -- which is what the "it
     * has no login" note tells people to put in front of this -- the
     * uncredentialed fetch is refused, and the browser decides the page
     * is not installable without saying why.
     */
    htmx_builder_begin_void(builder, "link");
    htmx_builder_attr(builder, "rel", "manifest");
    htmx_builder_attr(builder, "href", CLAWT_WEB_MANIFEST_PATH);
    htmx_builder_attr(builder, "crossorigin", "use-credentials");
    htmx_builder_end_void(builder);

    htmx_builder_begin_void(builder, "link");
    htmx_builder_attr(builder, "rel", "icon");
    htmx_builder_attr(builder, "type", "image/png");
    htmx_builder_attr(builder, "href", "/static/icons/clawtilla-192.png");
    htmx_builder_end_void(builder);

    htmx_builder_begin_void(builder, "link");
    htmx_builder_attr(builder, "rel", "apple-touch-icon");
    htmx_builder_attr(builder, "href", "/static/icons/clawtilla-180.png");
    htmx_builder_end_void(builder);

    htmx_builder_begin_void(builder, "meta");
    htmx_builder_attr(builder, "name", "theme-color");
    htmx_builder_attr(builder, "content", "#FBFBFA");
    htmx_builder_end_void(builder);

    htmx_builder_begin(builder, "style");
    htmx_builder_raw_html(builder, clawt_web_stylesheet());
    htmx_builder_end(builder);

    /*
     * A palette from disk, before the person's own overrides.
     *
     * A palette is a stylesheet, which is the whole point of it no
     * longer being an enum: the same file reaches both clients and each
     * applies it in its own vocabulary.  Emitted verbatim rather than
     * translated, because the two clients name their colours
     * differently and inventing a mapping would decide for the author
     * which half of their palette was real.
     *
     * Nothing at all for a built-in scheme -- those are already in the
     * stylesheet above, keyed by data-theme.
     */
    {
        g_autofree gchar *palette = clawt_web_palette_css(look);

        if (palette != NULL && *palette != '\0') {
            htmx_builder_begin(builder, "style");
            htmx_builder_raw_html(builder, palette);
            htmx_builder_end(builder);
        }
    }

    /*
     * The person's own overrides after the stylesheet, so they win on
     * specificity ties without !important.
     */
    {
        g_autofree gchar *overrides = clawt_web_look_css(look);

        if (*overrides != '\0') {
            htmx_builder_begin(builder, "style");
            htmx_builder_raw_html(builder, overrides);
            htmx_builder_end(builder);
        }
    }

    /*
     * Local, never a CDN.  This page starts and stops agents and runs
     * commands inside their computers, so a script fetched from a third
     * party on every load is a way for somebody else to do that.  It is
     * also the difference between working and not working on a tailnet
     * with no route to the open internet, which is the case this client
     * was built for.
     */
    htmx_builder_begin(builder, "script");
    htmx_builder_attr(builder, "src", "/static/htmx.min.js");
    htmx_builder_attr(builder, "defer", "defer");
    htmx_builder_end(builder);

    htmx_builder_begin(builder, "script");
    htmx_builder_attr(builder, "src", "/static/htmx-ext-sse.js");
    htmx_builder_attr(builder, "defer", "defer");
    htmx_builder_end(builder);

    /*
     * The theme is applied before the body paints, from a cookie the
     * appearance page writes.  Done after paint it is a visible flash of
     * the wrong palette on every navigation.
     *
     * A palette from a file gets its *base* mode here rather than its
     * own nick.  The stylesheet has a rule for `dark` and none for
     * `inkwell`, so setting the nick would leave every colour the
     * palette does not define falling back to the light defaults --
     * light chrome under dark colours, which is worse than either.  The
     * palette's own sheet is emitted above and still wins on the
     * colours it does define.
     */
    {
        const gchar *attr = NULL;

        if (look != NULL && look->theme != NULL) {
            g_autoptr(ClawtAppearance) probe = clawt_appearance_new();

            clawt_appearance_set_scheme(probe, look->theme);

            /*
             * A built-in keeps its own nick, because the stylesheet has
             * a block for it. Only a file palette is folded down.
             */
            if (g_strcmp0(clawt_appearance_get_scheme(probe),
                          look->theme) == 0 &&
                clawt_appearance_get_palette_css(probe) != NULL)
                attr = clawt_appearance_theme_nick(
                    clawt_appearance_get_theme(probe));
        }

        htmx_builder_begin(builder, "script");

        if (attr != NULL) {
            g_autofree gchar *script = g_strdup_printf(
                "document.documentElement.setAttribute('data-theme','%s');",
                attr);

            htmx_builder_raw_html(builder, script);
        } else {
            htmx_builder_raw_html(builder,
                "(function(){var m=document.cookie.match("
                "/(?:^|; )clawt_theme=([^;]*)/);"
                "if(m&&m[1]!=='system'){document.documentElement."
                "setAttribute('data-theme',decodeURIComponent(m[1]));}})();");
        }

        htmx_builder_end(builder);
    }

    /*
     * The sidebar's width, before the first paint, from this browser's
     * own storage.  The fleet's appearance.yaml is the desktop clients';
     * a cookie would be a round trip and a flash.  The handle itself is
     * bound once the page exists.  No script leaves the column at 17rem.
     */
    htmx_builder_begin(builder, "script");
    htmx_builder_raw_html(builder,
        "(function(){"
        "var KEY='clawt_sidebar_width',MIN=180,MAX=640,CONTENT=400,STEP=16;"
        "function read(){var n=parseInt(localStorage.getItem(KEY),10);"
          "if(!isFinite(n)||n<MIN)return 0;if(n>MAX)return MAX;return n;}"
        "function apply(px){if(px>0)document.documentElement.style."
          "setProperty('--clawt-sidebar',px+'px');"
          "else document.documentElement.style.removeProperty('--clawt-sidebar');}"
        "function cap(px){var room=window.innerWidth-CONTENT-8;"
          "if(room<MIN)room=MIN;if(px<MIN)px=MIN;if(px>MAX)px=MAX;"
          "if(px>room)px=room;return px;}"
        "function narrow(){return window.matchMedia('(max-width:56rem)').matches;}"
        "apply(read());"
        "function bind(){"
          "var h=document.getElementById('sidebar-resize');"
          "var bar=document.getElementById('sidebar');"
          "if(!h||h.getAttribute('data-bound'))return;"
          "h.setAttribute('data-bound','1');"
          "var drag=null,pending=null;"
          "function sync(){var v=read();var shown=v>0?cap(v):"
            "(bar?Math.round(bar.getBoundingClientRect().width):272);"
            "h.setAttribute('aria-valuemin',String(MIN));"
            "h.setAttribute('aria-valuemax',String(MAX));"
            "h.setAttribute('aria-valuenow',String(shown));}"
          "sync();"
          "h.addEventListener('pointerdown',function(e){"
            "if(e.button!==0||narrow()||!bar)return;"
            "drag={x:e.clientX,w:bar.getBoundingClientRect().width,start:read()};"
            "try{h.setPointerCapture(e.pointerId);}catch(err){}"
            "e.preventDefault();});"
          "h.addEventListener('pointermove',function(e){"
            "if(!drag)return;var next=cap(drag.w+(e.clientX-drag.x));"
            "apply(next);h.setAttribute('aria-valuenow',String(next));});"
          "function finish(e,cancel){if(!drag)return;"
            "var dx=e.clientX-drag.x;"
            "if(cancel||(dx<1&&dx>-1)){apply(drag.start);}"
            "else{var next=cap(drag.w+dx);"
              "try{localStorage.setItem(KEY,String(next));}catch(err){}"
              "apply(next);}"
            "drag=null;sync();}"
          "h.addEventListener('pointerup',function(e){finish(e,false);});"
          "h.addEventListener('pointercancel',function(e){finish(e,true);});"
          "h.addEventListener('dblclick',function(){"
            "try{localStorage.removeItem(KEY);}catch(err){}"
            "apply(0);sync();});"
          "h.addEventListener('keydown',function(e){if(narrow())return;"
            "var step=e.shiftKey?STEP*2:STEP;"
            "var cur=bar?Math.round(bar.getBoundingClientRect().width):MIN;"
            "var next=null;"
            "if(e.key==='ArrowLeft'||e.key==='ArrowDown')next=cur-step;"
            "else if(e.key==='ArrowRight'||e.key==='ArrowUp')next=cur+step;"
            "else if(e.key==='Home')next=MIN;"
            "else if(e.key==='End')next=MAX;"
            "else return;"
            "e.preventDefault();next=cap(next);apply(next);"
            "h.setAttribute('aria-valuenow',String(next));pending=next;});"
          "h.addEventListener('keyup',function(){if(pending==null)return;"
            "try{localStorage.setItem(KEY,String(pending));}catch(err){}"
            "pending=null;});"
        "}"
        "if(document.readyState==='loading')"
          "document.addEventListener('DOMContentLoaded',bind);"
        "else bind();"
        "})();");
    htmx_builder_end(builder);

    /*
     * Saying that something arrived while you were reading.
     *
     * The GTK client keeps a `following` flag and drives a rule in the
     * transcript and a pill from it, in one place, because a marker with
     * no pill or a pill with no marker is worse than neither. Here the
     * same state is the browser's scroll position, so it has to live in
     * the page -- but the pair and the rule about them are the same.
     *
     * Inline rather than a file, like the theme script above: this page
     * must work on a tailnet with no route to the internet, and a script
     * it fetches is a script that can drive the whole fleet.
     *
     * htmx swaps the whole transcript on every fleet event, so "what is
     * new" is counted rather than diffed: the number of messages before
     * the swap is where the rule goes after it. Both the rule and the
     * pill appear only when a swap actually brought something, never
     * merely because the reader scrolled up -- a control that is always
     * there says nothing.
     */
    htmx_builder_begin(builder, "script");
    htmx_builder_raw_html(builder,
        /*
         * Listeners on `document`, not on `document.body`. This script
         * runs in the head, where document.body is still null -- the
         * first addEventListener threw and took every handler with it,
         * including the one that opens a conversation at its newest
         * message. It reads perfectly and does nothing; the console said
         * so on the first real page load.
         */
        "(function(){"
        /* Save the composer before leaving: its ordinary one-second draft
         * debounce has not fired when somebody types and immediately jumps. */
        "var navigating=false;"
        "async function navigation_go(url){if(navigating){return;}navigating=true;"
        "var a=document.getElementById('composer-body');"
        "try{if(a&&a.getAttribute('hx-post')){"
        "var r=await fetch(a.getAttribute('hx-post'),{method:'POST',"
        "body:new URLSearchParams({body:a.value})});"
        "if(!r.ok){throw new Error('draft');}}window.location.href=url;"
        "}catch(error){navigating=false;"
        "var n=document.getElementById('navigation-error');"
        "if(!n){n=document.createElement('p');n.id='navigation-error';"
        "n.setAttribute('role','alert');a.parentNode.appendChild(n);}"
        "n.textContent='Could not save your draft. Try Go to again.';}}"
        "document.addEventListener('click',function(e){"
        "var a=e.target.closest?e.target.closest('#navigation-link'):null;"
        "if(a&&e.button===0&&!e.ctrlKey&&!e.metaKey&&!e.shiftKey&&!e.altKey){"
        "e.preventDefault();navigation_go(a.href);}});"
        /* Keyboard access survives fragment replacements through delegation. */
        "document.addEventListener('keydown',function(e){"
        "if(e.ctrlKey&&!e.altKey&&!e.shiftKey&&e.key.toLowerCase()==='k'){"
        "var q=document.getElementById('navigation-query');"
        "var a=document.getElementById('navigation-link');if(!q&&!a){return;}"
        "e.preventDefault();"
        "if(q){q.focus();q.select();return;}"
        "if(a){navigation_go(a.href);}}});"
        /* The browser zooms on Ctrl +/-/0 and Ctrl+scroll.  This name is
         * the parity marker for that; nothing here calls preventDefault
         * on those gestures, including over the office canvas. */
        "function clawt_zoom_native(){return true;}"
        /*
         * Right-click on an agent row, or a notification row, opens its
         * menu -- the `<details class="row-menu">` drawn as the row's
         * next sibling -- so the gesture that works in the GTK and lrg
         * clients works here.  Delegated on `document`, because the
         * sidebar is replaced on every fleet event.  A row with no menu
         * keeps the browser's own.  The first item that is not disabled
         * takes the focus.  A click anywhere else, or Escape, closes it.
         */
        "function close_menus(keep){"
        "var all=document.querySelectorAll('details.row-menu[open]');"
        "for(var i=0;i<all.length;i++){if(all[i]!==keep){all[i].open=false;}}}"
        "document.addEventListener('contextmenu',function(e){"
        "var row=e.target.closest?e.target.closest('.agent-row,.notice-row'):null;"
        "if(!row){return;}"
        "var m=row.nextElementSibling;"
        "if(!m||!m.classList.contains('row-menu')){return;}"
        "e.preventDefault();close_menus(m);m.open=true;"
        "var b=m.querySelector('button:not([disabled])');if(b){b.focus();}});"
        "document.addEventListener('click',function(e){"
        "var m=e.target.closest?e.target.closest('details.row-menu'):null;"
        "close_menus(m);});"
        "document.addEventListener('keydown',function(e){"
        "if(e.key==='Escape'){close_menus(null);}});"
        "var seen=-1,mark=false,keep=0,held=-1;"
        "function box(){return document.getElementById('transcript');}"
        "function pill(){return document.getElementById('jump-pill');}"
        "function at_end(b){return b.scrollHeight-b.scrollTop-b.clientHeight<40;}"
        "function to_end(){var b=box();if(b){b.scrollTop=b.scrollHeight;}"
        "var p=pill();if(p){p.classList.remove('on');}"
        "var r=document.getElementById('unread-rule');"
        "if(r&&r.parentNode){r.parentNode.removeChild(r);}mark=false;}"
        "document.addEventListener('click',function(e){"
        "var p=pill();if(p&&(e.target===p||p.contains(e.target))){to_end();}});"
        /* Before the swap: how much was there, and were we at the end. */
        "document.addEventListener('htmx:beforeSwap',function(e){"
        "var b=box();if(!b||e.detail.target.id!=='transcript'){return;}"
        "keep=b.scrollTop;"
        "seen=at_end(b)?-1:b.querySelectorAll('.msg').length;"
        /*
         * And where a "New messages" rule stands, counted in messages
         * above it.  The daemon draws one on opening a conversation,
         * from its read mark; the mark then moves to the end, so the
         * next fragment comes back without it, and it is put back here
         * at the same place rather than vanishing on the first event.
         */
        "held=-1;var r=document.getElementById('unread-rule');"
        "if(r){var all=b.querySelectorAll('.msg,#unread-rule');held=0;"
        "for(var i=0;i<all.length&&all[i]!==r;i++){held++;}}});"
        /* After: follow, or say what came in while we were not. */
        "document.addEventListener('htmx:afterSwap',function(e){"
        "var b=box();if(!b||e.detail.target.id!=='transcript'){return;}"
        "var msgs=b.querySelectorAll('.msg');"
        "if(held>=0&&held<msgs.length&&!document.getElementById('unread-rule')){"
        "var q=document.createElement('div');"
        "q.className='unread-rule';q.id='unread-rule';"
        "q.appendChild(document.createTextNode('New messages'));"
        "msgs[held].parentNode.insertBefore(q,msgs[held]);}"
        "if(seen<0){b.scrollTop=b.scrollHeight;return;}"
        /*
         * Put back where they were reading. The swap replaces the whole
         * element, so the browser has nothing to restore from and a
         * reader who had scrolled up was thrown to the top of the
         * conversation on every fleet event -- which is the opposite of
         * what refusing to auto-scroll is for. Messages only ever arrive
         * at the end, so the offset above them has not moved.
         */
        "b.scrollTop=keep;"
        "if(msgs.length<=seen){return;}"
        "var p=pill();if(p){p.classList.add('on');}"
        "if(mark||document.getElementById('unread-rule')){return;}"
        "var r=document.createElement('div');"
        "r.className='unread-rule';r.id='unread-rule';"
        "r.appendChild(document.createTextNode('New messages'));"
        "msgs[seen].parentNode.insertBefore(r,msgs[seen]);mark=true;});"
        /* A reaction sent from the picker, which outlives the swap. */
        "document.addEventListener('htmx:afterRequest',function(e){"
        "var f=e.detail.elt;var d=f&&f.closest&&f.closest('.react-picker');"
        "if(d&&e.detail.successful){d.removeAttribute('open');"
        "var i=d.querySelector('.emoji-field');if(i){i.value='';}}});"
        /* Opening a conversation starts at the newest message. */
        "document.addEventListener('DOMContentLoaded',function(){"
        "var b=box();if(b){b.scrollTop=b.scrollHeight;}});"
        /*
         * Scrolling back down by hand clears both, the way returning to
         * the bottom does in the GTK client -- the marker describes
         * where reading stopped, and it has not stopped there any more.
         *
         * On `document` in the capture phase, because scroll does not
         * bubble and because the transcript element itself is replaced
         * on every fleet event: a listener bound to it survives exactly
         * until the next arrival, which is the one moment it is needed.
         * Bound directly, it cleared nothing after the first swap and
         * looked like it worked, since the first swap is also the first
         * test anybody runs.
         */
        "document.addEventListener('scroll',function(e){"
        "var b=box();if(!b||e.target!==b||!mark){return;}"
        "if(at_end(b)){to_end();}},true);"
        /*
         * The `/` completions.
         *
         * Delegated on `document` for the same reason everything else
         * here is: htmx replaces the composer on every fleet event, so a
         * listener bound to the textarea survives exactly until the next
         * arrival -- which is the moment it stops working, and the first
         * swap is also the first thing anybody tests.
         *
         * The list is asked for once per composer, on the first `/`.
         * Clicking an entry only fills the box; sending is still the
         * ordinary submit, and the expansion happens in the daemon so
         * that this client and the GTK one send identical text.
         */
        "function slash(){return document.getElementById('slash-popover');}"
        "document.addEventListener('input',function(e){"
        "var a=e.target;if(!a||a.id!=='composer-body'){return;}"
        "var p=slash();if(!p){return;}"
        "var v=a.value;"
        "var on=v.charAt(0)==='/'&&v.indexOf(' ')<0&&v.indexOf('\\n')<0;"
        "if(!on){p.classList.remove('on');return;}"
        "p.classList.add('on');"
        "if(!p.dataset.loaded){p.dataset.loaded='1';"
        "p.dispatchEvent(new CustomEvent('clawtilla:slash'));}"
        "var q=v.slice(1).toLowerCase();"
        "var items=p.querySelectorAll('.slash-item');"
        "for(var i=0;i<items.length;i++){"
        "var n=(items[i].dataset.command||'').slice(1).toLowerCase();"
        "items[i].style.display=n.indexOf(q)===0?'':'none';}});"

        /*
         * The `@` completions.
         *
         * Same delegation and the same reason as the slash list, and
         * deliberately the same markup, so one stylesheet rule paints
         * both.  What differs is the two things a mention cannot share:
         * the prefix is taken at the cursor rather than at the start of
         * the line, because somebody who goes back to correct an `@` is
         * typing in the middle of a written message; and choosing one
         * *inserts*, where a command replaces the whole box.  Replacing
         * here would throw away the message somebody is halfway through.
         *
         * This decides what to offer and nothing else.  Whether an
         * `@name` reaches anybody is settled by clawt_mention_names() in
         * the daemon -- which is why the list is rendered from the
         * room's members and never assembled from what was typed.
         */
        "function mentions(){"
        "return document.getElementById('mention-popover');}"
        /*
         * The half-written name to the left of the cursor, or null when
         * the cursor is not in one.  An empty string is not null: it is
         * an `@` that has just been typed, and reading the two as the
         * same thing would keep the list shut until a letter followed --
         * which is exactly when somebody has stopped needing the names.
         *
         * The two character classes are not the same class, and neither
         * is a typo.  What may precede the `@` is whatever
         * `character_joins_a_word()` accepts, which is Unicode-aware --
         * hence \p{L}\p{N} rather than A-Za-z0-9, so that a name typed
         * after an accented word is judged here the way the daemon
         * judges it.  What may follow it is what an id may contain,
         * which is ASCII.
         */
        "function at_prefix(a){"
        "var v=a.value,i=a.selectionStart,j=i;"
        "if(a.selectionEnd!==i){return null;}"
        "while(j>0){var c=v.charAt(j-1);"
        "if(c==='@'){"
        "var b=j>1?v.charAt(j-2):'';"
        "if(b&&/[\\p{L}\\p{N}_@-]/u.test(b)){return null;}"
        "return v.slice(j,i);}"
        "if(!/[A-Za-z0-9_-]/.test(c)){return null;}"
        "j--;}"
        "return null;}"
        "document.addEventListener('input',function(e){"
        "var a=e.target;if(!a||a.id!=='composer-body'){return;}"
        "var p=mentions();if(!p){return;}"
        "var q=at_prefix(a);"
        "if(q===null){p.classList.remove('on');return;}"
        "q=q.toLowerCase();"
        "var items=p.querySelectorAll('.mention-item'),shown=0;"
        "for(var i=0;i<items.length;i++){"
        "var n=(items[i].dataset.mention||'').toLowerCase();"
        "var on=n.indexOf(q)===0;"
        "items[i].style.display=on?'':'none';if(on){shown++;}}"
        "if(shown){p.classList.add('on');}"
        "else{p.classList.remove('on');}});"
        /*
         * The `:shortcode` completions (0.83.0).  The prefix rule is
         * clawt_emoji_prefix_at()'s, so every client opens on the same
         * keystrokes: a colon starting a word (nothing, a space or an
         * opening bracket before it) and two or more shortcode
         * characters after it -- never "12:30" or "http://".  The rows
         * come from /f/emoji; a reply to an older keystroke is dropped.
         */
        "function emojis(){"
        "return document.getElementById('emoji-popover');}"
        "function colon_prefix(a){"
        "var v=a.value,i=a.selectionStart,j=i;"
        "if(a.selectionEnd!==i){return null;}"
        "while(j>0&&/[A-Za-z0-9_+-]/.test(v.charAt(j-1))){j--;}"
        "if(j===0||v.charAt(j-1)!==':'){return null;}"
        "if(i-j<2){return null;}"
        "if(j>1&&!/[\\s(\\[{\"']/.test(v.charAt(j-2))){return null;}"
        "return v.slice(j,i);}"
        "var cmp_emoji_seq=0;"
        "document.addEventListener('input',function(e){"
        "var a=e.target;if(!a||a.id!=='composer-body'){return;}"
        "var p=emojis();if(!p){return;}"
        "var q=colon_prefix(a);"
        "if(q===null){p.classList.remove('on');p.textContent='';return;}"
        "var n=++cmp_emoji_seq;"
        "fetch('/f/emoji?q='+encodeURIComponent(q)).then(function(r){"
        "return r.text();}).then(function(h){"
        "if(n!==cmp_emoji_seq){return;}"
        "p.innerHTML=h;"
        "if(p.querySelector('.emoji-item')){p.classList.add('on');}"
        "else{p.classList.remove('on');}});});"
        /*
         * Every name here carries a `cmp_` prefix, because this whole
         * script is one IIFE and its scope is shared.  A plain
         * `function mark()` was silently replaced by the transcript's
         * `var mark=false` -- the declaration hoists, the assignment
         * then runs over it, and the only symptom was a completion list
         * that would not move under the arrow keys, with one
         * "mark is not a function" in a console nobody had open.
         *
         * Choosing one, from a click or from the keyboard.
         *
         * One function for both kinds of row and both ways of picking
         * one, because the alternative is four copies of "what does
         * choosing this mean" and they drift.  A command replaces the
         * whole box -- it has to be the first thing on the line -- and
         * a mention replaces only the half-typed name, so that
         * completing an `@` in the middle of a written message leaves
         * the rest of it alone.
         */
        "function cmp_choose(it){"
        "var a=document.getElementById('composer-body');"
        "if(!it||!a){return false;}"
        "if(it.dataset.command){"
        "a.value=it.dataset.command+' ';a.focus();"
        "var s=slash();if(s){s.classList.remove('on');}"
        "return true;}"
        "if(it.dataset.emoji){"
        "var q=colon_prefix(a);if(q===null){return false;}"
        "var i=a.selectionStart,g=it.dataset.emoji;"
        "a.value=a.value.slice(0,i-q.length-1)+g+a.value.slice(i);"
        "a.focus();"
        "a.selectionStart=a.selectionEnd=i-q.length-1+g.length;"
        "var ep=emojis();if(ep){ep.classList.remove('on');}"
        "return true;}"
        "if(!it.dataset.mention){return false;}"
        "var q=at_prefix(a);if(q===null){return false;}"
        "var i=a.selectionStart,name=it.dataset.mention+' ';"
        "a.value=a.value.slice(0,i-q.length)+name+a.value.slice(i);"
        "a.focus();"
        "a.selectionStart=a.selectionEnd=i-q.length+name.length;"
        "var m=mentions();if(m){m.classList.remove('on');}"
        "return true;}"
        "document.addEventListener('click',function(e){"
        "var it=e.target.closest?"
        "e.target.closest('.slash-item,.mention-item,.emoji-item'):null;"
        "if(!it){return;}"
        "e.preventDefault();cmp_choose(it);});"
        /*
         * Keyboard navigation, over whichever list is open.
         *
         * The two cannot both be open -- `/` and `@` cannot both begin
         * the word under the cursor -- so "the open one" is a complete
         * answer and there is no notion of which list has focus.
         *
         * Only the *visible* items are walked: the lists are filtered
         * by hiding rows, so counting all of them would arrow through
         * names that are not on screen.
         */
        "function cmp_open(){"
        "var l=[slash(),mentions(),emojis()];"
        "for(var i=0;i<l.length;i++){"
        "if(l[i]&&l[i].classList.contains('on')){return l[i];}}"
        "return null;}"
        "function cmp_shown(p){"
        "var all=p.querySelectorAll('.slash-item,.mention-item,.emoji-item'),out=[];"
        "for(var i=0;i<all.length;i++){"
        "if(all[i].style.display!=='none'){out.push(all[i]);}}"
        "return out;}"
        "function cmp_active(p){return p.querySelector('.completion-active');}"
        "function cmp_mark(items,n){"
        "for(var i=0;i<items.length;i++){"
        "items[i].classList.toggle('completion-active',i===n);}"
        "if(items[n]&&items[n].scrollIntoView){"
        "items[n].scrollIntoView({block:'nearest'});}}"
        /*
         * Down from nothing takes the first and Up takes the last, so
         * "open the list, press Up, press Return" reaches the bottom of
         * a long roster without arrowing through it.
         */
        "function cmp_move(p,d){"
        "var items=cmp_shown(p);if(!items.length){return false;}"
        "var cur=items.indexOf(cmp_active(p));"
        "var n=cur<0?(d>0?0:items.length-1)"
        ":((cur+d)+items.length)%items.length;"
        "cmp_mark(items,n);return true;}"
        "document.addEventListener('keydown',function(e){"
        "var a=e.target;if(!a||a.id!=='composer-body'){return;}"
        "var p=cmp_open();if(!p){return;}"
        "if(e.key==='ArrowDown'){"
        "if(cmp_move(p,1)){e.preventDefault();}return;}"
        "if(e.key==='ArrowUp'){"
        "if(cmp_move(p,-1)){e.preventDefault();}return;}"
        "if(e.key==='Escape'){"
        "p.classList.remove('on');cmp_mark(cmp_shown(p),-1);"
        "e.preventDefault();return;}"
        "if(e.key==='Tab'){"
        "var items=cmp_shown(p),it=cmp_active(p)||items[0];"
        "if(cmp_choose(it)){e.preventDefault();}return;}"
        /*
         * Return takes the highlighted row and nothing else.  With none
         * highlighted it is left alone, so Return goes on doing what it
         * did before the list existed -- which in this box is a
         * newline, and in the GTK client is a send.  Either way, the
         * list being open is not a reason to change it.
         */
        "if(e.key==='Enter'&&!e.shiftKey){"
        "if(cmp_choose(cmp_active(p))){e.preventDefault();}}});"
        /*
         * Return sends; Shift+Return is a newline.
         *
         * The GTK composer has always worked this way and this one
         * never did: a textarea does not submit its form on Return the
         * way a single-line input does, so the only way to send from
         * here was to reach for the mouse -- and Shift+Return, the
         * gesture people use to avoid sending, did the same thing as
         * Return, which is the confusing half.
         *
         * Registered after the completion handler and deferring to it
         * through `defaultPrevented`: both listen on `document`, and
         * preventing the default does not stop the event reaching the
         * next listener.  So a Return that took a highlighted name must
         * not also send the half-written message it just completed.
         */
        "document.addEventListener('keydown',function(e){"
        "var a=e.target;"
        "if(!a||a.id!=='composer-body'||a.tagName!=='TEXTAREA'){return;}"
        "if(e.key!=='Enter'||e.shiftKey||e.ctrlKey||e.metaKey||e.altKey){"
        "return;}"
        /*
         * Mid-composition Return chooses a candidate; it is not a
         * send.  Without this an IME user cannot type a message at
         * all, because the first character they confirm posts it.
         * `keyCode===229` is the older browsers' spelling of the same
         * thing and costs one comparison.
         */
        "if(e.isComposing||e.keyCode===229){return;}"
        "if(e.defaultPrevented){return;}"
        "var f=a.form;if(!f){return;}"
        "e.preventDefault();"
        /*
         * The Send button rather than the form: this form is both a
         * native POST and an htmx one, and clicking the button somebody
         * could have clicked themselves goes down whichever path is
         * actually wired -- where requestSubmit() would depend on htmx
         * seeing the synthetic submit event.
         */
        "var b=f.querySelector('button[type=\"submit\"]');"
        "if(b){b.click();}"
        "else if(f.requestSubmit){f.requestSubmit();}});"
        /*
         * Refiltering invalidates the highlight: it described a row
         * that may now be hidden, or a different name.
         */
        "document.addEventListener('input',function(e){"
        "var a=e.target;if(!a||a.id!=='composer-body'){return;}"
        "var l=[slash(),mentions(),emojis()];"
        "for(var i=0;i<l.length;i++){"
        "if(!l[i]){continue;}"
        "var act=l[i].querySelector('.completion-active');"
        "if(act){act.classList.remove('completion-active');}}});"
        /*
         * Files sent with a message: paste, drop, and the chips.
         *
         * Everything goes through the composer's one file input, so
         * what is posted is exactly what the chips show -- the chips
         * are redrawn from `input.files` rather than kept beside it.
         * DataTransfer is the only way a page may set an input's
         * files, which is what lets a pasted screenshot and a dropped
         * PDF join whatever the picker already chose.  Delegated from
         * the document, as everything here is, because htmx replaces
         * the composer on a swap.
         */
        "function picked(){return document.getElementById('composer-files');}"
        "function chips(){var i=picked(),c=document.getElementById("
        "'composer-chips');if(!i||!c){return;}c.textContent='';"
        "Array.prototype.forEach.call(i.files,function(f,n){"
        "var s=document.createElement('span');s.className='file-chip';"
        "s.appendChild(document.createTextNode(f.name));"
        "var x=document.createElement('button');x.type='button';"
        "x.className='file-chip-drop';x.dataset.index=String(n);"
        "x.setAttribute('aria-label','Do not send '+f.name);"
        "x.textContent='\\u00d7';s.appendChild(x);c.appendChild(s);});}"
        /*
         * A file over the limit is refused as it is chosen, by name and
         * with the limit, and the others stay (VENTURE #976).  Every way
         * in -- the picker, a paste, a drop -- ends in fit_files().  The
         * notice is outside the chips' own redraw, which would erase it.
         */
        "function fit_files(){var i=picked();if(!i){return;}"
        "var max=" G_STRINGIFY(CLAWT_ATTACHMENT_MAX_MIB) "*1048576,big=[];"
        "Array.prototype.forEach.call(i.files,function(f){"
        "if(f.size>max){big.push(f);}});"
        "if(big.length){"
        "if(typeof DataTransfer==='undefined'){i.value='';}else{"
        "var d=new DataTransfer();"
        "Array.prototype.forEach.call(i.files,function(f){"
        "if(f.size<=max){d.items.add(f);}});i.files=d.files;}}"
        "chips();var c=document.getElementById('composer-chips');"
        "big.forEach(function(f){if(!c){return;}"
        "var m=document.createElement('span');m.className='file-chip';"
        "m.textContent=f.name+' is '+(Math.ceil(f.size/104857.6)/10)"
        ".toFixed(1)+' MiB, over the " G_STRINGIFY(CLAWT_ATTACHMENT_MAX_MIB)
        " MiB a file sent with a message may be; put it in a shared folder "
        "instead';c.appendChild(m);});}"
        "function add_files(list){var i=picked();"
        "if(!i||!list||!list.length||typeof DataTransfer==='undefined'){"
        "return false;}var d=new DataTransfer();"
        "Array.prototype.forEach.call(i.files,function(f){d.items.add(f);});"
        "Array.prototype.forEach.call(list,function(f){d.items.add(f);});"
        "i.files=d.files;fit_files();return true;}"
        "document.addEventListener('change',function(e){"
        "if(e.target&&e.target.id==='composer-files'){fit_files();}});"
        "document.addEventListener('click',function(e){"
        "var b=e.target.closest?e.target.closest('.file-chip-drop'):null;"
        "var i=picked();if(!b||!i){return;}e.preventDefault();"
        "var k=parseInt(b.dataset.index,10),d=new DataTransfer();"
        "Array.prototype.forEach.call(i.files,function(f,n){"
        "if(n!==k){d.items.add(f);}});i.files=d.files;chips();});"
        /*
         * A paste with files in it is an attachment; a paste of text
         * is left alone, so copying a paragraph still types it.
         */
        "document.addEventListener('paste',function(e){"
        "if(!e.target||e.target.id!=='composer-body'){return;}"
        "var c=e.clipboardData;if(!c||!c.files||!c.files.length){return;}"
        "if(add_files(c.files)){e.preventDefault();}});"
        "function over_composer(e){return e.target&&e.target.closest&&"
        "e.target.closest('.composer')&&picked();}"
        "document.addEventListener('dragover',function(e){"
        "if(over_composer(e)){e.preventDefault();}});"
        "document.addEventListener('drop',function(e){"
        "if(!over_composer(e)||!e.dataTransfer||"
        "!e.dataTransfer.files.length){return;}"
        "if(add_files(e.dataTransfer.files)){e.preventDefault();}});"
        /*
         * A choice past what one post may carry is refused here, before
         * anything is sent (VENTURE #906): the server refuses a body over
         * CLAWT_WEB_COMPOSER_MAX_BODY with a bare 413 before any handler
         * runs, and the typed text went with it.  Cancelling htmx's
         * request keeps the form as it is.
         */
        "document.addEventListener('htmx:beforeRequest',function(e){"
        "var f=e.target&&e.target.querySelector?"
        "e.target.querySelector('#composer-files'):null;"
        "if(!f||!f.files||!f.files.length){return;}var t=0;"
        "Array.prototype.forEach.call(f.files,function(x){t+=x.size;});"
        "if(t+65536<=" G_STRINGIFY(CLAWT_WEB_COMPOSER_MAX_BODY) "){return;}"
        "e.preventDefault();var c=document.getElementById('composer-chips');"
        "if(c){var m=document.createElement('span');m.className='file-chip';"
        "m.textContent='These files are '+Math.ceil(t/1048576)+' MB together, "
        "over the '+Math.floor(" G_STRINGIFY(CLAWT_WEB_COMPOSER_MAX_BODY)
        "/1048576)+' MB one message carries: send some of them in another "
        "message.';c.appendChild(m);}});"
        /*
         * After a send the form is reset, which empties the input but
         * fires before it does -- so the chips are redrawn a tick later.
         */
        "document.addEventListener('reset',function(e){"
        "if(e.target&&e.target.querySelector&&"
        "e.target.querySelector('#composer-files')){setTimeout(chips,0);}});"
        /*
         * A profile picture, larger.
         *
         * Delegated for the reason everything else here is: htmx
         * replaces the whole transcript on every fleet event, so a
         * listener bound to a face survives until the next arrival --
         * which is the moment it stops working, and the first swap is
         * also the first thing anybody tests.
         *
         * The `src` is set from the button's own attribute rather than
         * being present in the markup, so the overlay costs no request
         * until somebody opens it -- and then costs none either, since
         * it is the URL the face beside it already fetched.  Cleared
         * again on close so a picture that has since changed is
         * re-asked for rather than served from a node holding the old
         * one.
         */
        /*
         * Faces (0.53.0).  The blink is the stylesheet's; this only
         * turns the eyes.  While the pointer is over an agent's row, a
         * face, or a face picker, every face in it looks toward the
         * pointer -- the same rule as GTK and lrg, from
         * clawt_face_look_at(): full at three radii, gentler closer.
         * Leaving puts them back.  Still when the browser asks for
         * reduced motion or the reader chose still faces.
         */
        "var face_area=null;"
        "function face_still(){return(window.matchMedia&&"
        "matchMedia('(prefers-reduced-motion: reduce)').matches)||"
        "getComputedStyle(document.documentElement)"
        ".getPropertyValue('--face-motion').trim()==='0';}"
        "function face_rest(a){if(!a){return;}"
        "a.querySelectorAll('svg.face').forEach(function(s){"
        "s.style.setProperty('--look-x','0');"
        "s.style.setProperty('--look-y','0');});}"
        "document.addEventListener('pointermove',function(e){"
        "var a=e.target&&e.target.closest?"
        "e.target.closest('.agent-row,.web-face,.face-picker'):null;"
        "if(a!==face_area){face_rest(face_area);face_area=a;}"
        "if(!a||face_still()){return;}"
        "a.querySelectorAll('svg.face').forEach(function(s){"
        "var r=s.getBoundingClientRect(),rad=r.width/2;if(!rad){return;}"
        "var dx=e.clientX-(r.left+rad),dy=e.clientY-(r.top+rad),"
        "d=Math.sqrt(dx*dx+dy*dy);if(d<0.001){dx=0;dy=0;d=1;}"
        "var m=Math.min(1,d/(3*rad));"
        "s.style.setProperty('--look-x',(dx/d*m).toFixed(3));"
        "s.style.setProperty('--look-y',(dy/d*m).toFixed(3));});});"
        "document.addEventListener('pointerleave',function(){"
        "face_rest(face_area);face_area=null;});"
        /*
         * The face picker: the radios are the form and work without
         * this; it keeps the preview showing the chosen tile, paints
         * every tile in the chosen colour (with eyes picked by the same
         * contrast rule as clawt_face_eye_color()), and makes Shuffle
         * pick a random shape and palette colour.
         */
        "function face_lin(c){c=c/255;return c<=0.04045?c/12.92:"
        "Math.pow((c+0.055)/1.055,2.4);}"
        "function face_eye(h){var m=/^#([0-9a-f]{3}|[0-9a-f]{6})$/i.exec(h);"
        "if(!m){return'#1b1b22';}var x=m[1];if(x.length===3){"
        "x=x[0]+x[0]+x[1]+x[1]+x[2]+x[2];}"
        "var l=0.2126*face_lin(parseInt(x.substr(0,2),16))+"
        "0.7152*face_lin(parseInt(x.substr(2,2),16))+"
        "0.0722*face_lin(parseInt(x.substr(4,2),16));"
        "return l<0.19?'#f6f5f4':'#1b1b22';}"
        "function face_pick(p){"
        "var c=p.querySelector('input[name=\"color\"]:checked');"
        "var col=(c&&c.value)||p.dataset.autoColor;"
        "p.querySelectorAll('.face-body').forEach(function(b){"
        "b.setAttribute('fill',col);});"
        "p.querySelectorAll('.face-eyes').forEach(function(g){"
        "g.setAttribute('fill',face_eye(col));});"
        "var f=p.querySelector('input[name=\"face\"]:checked');"
        "var t=f?f.parentNode.querySelector('svg'):null;"
        "var pv=p.querySelector('.face-preview');if(!pv){return;}"
        "pv.innerHTML=t?t.outerHTML:"
        "'<span class=\"face-initials\">Aa</span>';"
        "var s=pv.querySelector('svg');if(s){s.setAttribute('width','96');"
        "s.setAttribute('height','96');}}"
        "document.addEventListener('change',function(e){"
        "var p=e.target&&e.target.closest?"
        "e.target.closest('.face-picker'):null;if(p){face_pick(p);}});"
        "document.addEventListener('click',function(e){"
        "var b=e.target&&e.target.closest?"
        "e.target.closest('.face-shuffle'):null;if(!b){return;}"
        "e.preventDefault();var p=b.closest('.face-picker');"
        "['face','color'].forEach(function(n){"
        "var o=p.querySelectorAll('input[name=\"'+n+'\"]:not([value=\"\"])"
        ":not([value=\"initials\"])');"
        "if(o.length){o[Math.floor(Math.random()*o.length)].checked=true;}});"
        "face_pick(p);});"
        "function zoom(){return document.getElementById('avatar-zoom');}"
        "function unzoom(){var z=zoom();if(!z){return;}"
        "z.classList.remove('on');var i=z.querySelector('img');"
        "if(i){i.removeAttribute('src');}}"
        "document.addEventListener('click',function(e){"
        "var b=e.target.closest?e.target.closest('.avatar-zoom'):null;"
        "var z=zoom();if(!z){return;}"
        "if(b){e.preventDefault();var i=z.querySelector('img');"
        "if(i){i.src=b.dataset.zoom||'';i.alt=b.dataset.zoomAlt||'';}"
        "z.classList.add('on');return;}"
        "if(e.target===z||z.contains(e.target)){unzoom();}});"
        /* Escape closes it, the way it closes the GTK window. */
        "document.addEventListener('keydown',function(e){"
        "if(e.key==='Escape'){unzoom();}});"
        /*
         * A folded request's "Show less" closes the <details> it is in,
         * and the exchange panel's Close (or Escape) empties the panel,
         * which the stylesheet hides when it is empty.  Delegated from
         * the document, because the transcript is swapped on every
         * fleet event and a listener bound to a button would go with it.
         */
        "function unexchange(){var x=document.getElementById("
        "'exchange-panel');if(x){x.innerHTML='';}}"
        "document.addEventListener('click',function(e){"
        "var l=e.target.closest?e.target.closest('.fold-less'):null;"
        "if(l){var d=l.closest('details');if(d){d.open=false;}return;}"
        "if(e.target.closest&&e.target.closest('.exchange-close')){"
        "unexchange();}});"
        "document.addEventListener('keydown',function(e){"
        "if(e.key==='Escape'){unexchange();}});"
        "})();");
    htmx_builder_end(builder);

    /*
     * The pairing code's countdown, ticking in the browser.
     *
     * The page carries how many seconds the code had left when it was
     * rendered, not the daemon's clock: a browser on another machine
     * counting down to the daemon's `expires_at` is only right when the
     * two clocks agree.  The text matches clawt_device_countdown_text(),
     * which renders the first value server-side, so nothing jumps when
     * the first tick lands.  Polled from the document rather than bound
     * to the element, because an htmx swap replaces the element.
     */
    htmx_builder_begin(builder, "script");
    htmx_builder_raw_html(builder,
        "(function(){"
        "function tick(){"
        "document.querySelectorAll('[data-pair-expires-in]').forEach("
        "function(n){"
        "if(!n.dataset.pairDeadline){n.dataset.pairDeadline=String("
        "Date.now()+1000*parseInt(n.dataset.pairExpiresIn,10));}"
        "var left=Math.round((parseInt(n.dataset.pairDeadline,10)-"
        "Date.now())/1000);"
        "if(left<=0){n.textContent='expired';"
        "document.querySelectorAll('.pair-code').forEach(function(c){"
        "c.classList.add('expired');});return;}"
        "var s=left%60;n.textContent=Math.floor(left/60)+':'+"
        "(s<10?'0':'')+s;});}"
        "setInterval(tick,1000);"
        "document.addEventListener('htmx:afterSwap',tick);"
        "})();");
    htmx_builder_end(builder);

    /*
     * The host side of an MCP app's view (the MCP Apps extension, over
     * postMessage).  A message counts only when it came from one of the
     * app frames on this page -- its source is that frame's window, the
     * one check an opaque origin leaves, since it cannot be named.  The
     * view is answered `ui/initialize`, handed the tool's input and
     * result once it says it is ready, and resized when it asks.  A
     * `tools/call` is forwarded, as the view sent it, to this app's own
     * route (`data-app-call`), where the web client reads it
     * (clawt_web_app_bridge_parse()) and the daemon runs it through the
     * agent's relay and rules; the JSON-RPC answer comes back whole and
     * is posted into the view.  The fetch is same-origin, made by this
     * page and never by the view, whose origin is opaque.  Every other
     * request -- opening links, writing into the conversation -- is
     * refused.  On `window`, which exists in the head; `document.body`
     * does not.
     *
     * Nothing here asks whether the frame has loaded twice.  That was once
     * read as the view having gone somewhere else, and it is also what a
     * view that reloads or rewrites itself does, which then got no answer
     * again and never learnt why.  The page's `frame-src` stops the going.
     */
    htmx_builder_begin(builder, "script");
    htmx_builder_raw_html(builder,
        "(function(){"
        "function find(src){var f=document.querySelectorAll('iframe.app-view');"
        "for(var i=0;i<f.length;i++){if(f[i].contentWindow===src){"
        "return f[i];}}"
        "return null;}"
        "function data(f,k){var h=f.closest('.app-frame');"
        "try{return JSON.parse(h.getAttribute(k)||'null');}catch(x){return null;}}"
        "function post(f,m){f.contentWindow.postMessage(m,'*');}"
        "function theme(){var t=document.documentElement.getAttribute('data-theme');"
        "if(t==='dark'||t==='light'){return t;}"
        "return(window.matchMedia&&window.matchMedia('(prefers-color-scheme: dark)')"
        ".matches)?'dark':'light';}"
        "window.addEventListener('message',function(e){"
        "var f=find(e.source);if(!f){return;}"
        "var m=e.data;if(!m||typeof m!=='object'||m.jsonrpc!=='2.0'){return;}"
        "if(m.method==='ui/initialize'&&m.id!==undefined){"
        "post(f,{jsonrpc:'2.0',id:m.id,result:{protocolVersion:'2026-01-26',"
        "hostInfo:{name:'clawtilla'},hostCapabilities:{},"
        "hostContext:{theme:theme()}}});return;}"
        "if(m.method==='ui/notifications/initialized'){"
        "post(f,{jsonrpc:'2.0',method:'ui/notifications/tool-input',"
        "params:{arguments:data(f,'data-app-input')||{}}});"
        "var r=data(f,'data-app-result');"
        "if(r){post(f,{jsonrpc:'2.0',method:'ui/notifications/tool-result',"
        "params:r});}return;}"
        "if(m.method==='ui/notifications/size-changed'){"
        "var h=m.params&&m.params.height;if(typeof h==='number'){"
        "f.style.height=Math.max(120,Math.min(1600,Math.round(h)))+'px';}"
        "return;}"
        "if(m.method==='tools/call'&&m.id!==undefined){"
        "var u=f.closest('.app-frame').getAttribute('data-app-call');"
        "if(!u){post(f,{jsonrpc:'2.0',id:m.id,error:{code:-32601,"
        "message:'this app cannot call its server here'}});return;}"
        "fetch(u,{method:'POST',credentials:'same-origin',"
        "headers:{'Content-Type':'application/json'},body:JSON.stringify(m)})"
        ".then(function(r){return r.json();})"
        ".then(function(a){if(a&&a.jsonrpc==='2.0'){post(f,a);}})"
        ".catch(function(){post(f,{jsonrpc:'2.0',id:m.id,error:{code:-32603,"
        "message:'the call did not reach clawtilla'}});});return;}"
        "if(m.id!==undefined&&typeof m.method==='string'){"
        "post(f,{jsonrpc:'2.0',id:m.id,error:{code:-32601,"
        "message:'not supported by clawtilla'}});}"
        "});"
        "})();");
    htmx_builder_end(builder);

    htmx_builder_end(builder);  /* head */

    htmx_builder_begin(builder, "body");
    htmx_builder_attr(builder, "hx-ext", "sse");
    htmx_builder_attr(builder, "sse-connect", "/events");

    /*
     * One picture viewer for the whole document.
     *
     * Here rather than beside each face because a run header is drawn
     * once per run: a conversation with thirty turns from one agent
     * would otherwise carry thirty elements with the same id, which is
     * invalid and which the first `getElementById` resolves in favour
     * of whichever came first.
     *
     * It is also outside the transcript on purpose.  htmx swaps that
     * element whole on every fleet event, and an overlay somebody had
     * open would vanish mid-look.
     */
    htmx_builder_begin(builder, "div");
    htmx_builder_attr(builder, "id", "avatar-zoom");
    htmx_builder_begin(builder, "img");
    htmx_builder_attr(builder, "alt", "");
    htmx_builder_end(builder);
    htmx_builder_end(builder);
}

static void
close_document(HtmxBuilder *builder)
{
    htmx_builder_end(builder);  /* body */
    htmx_builder_end(builder);  /* html */
}

/*
 * The Matrix verification prompt's slot: empty until a `verify` event,
 * then whatever /verify/prompt answers, which is this slot again with
 * the dialog in it (VENTURE #716).  @page names this page's own set of
 * prompts on the server, so two tabs each prompt once and a prompt one
 * tab closed stays closed in that tab only.  Nothing is fetched at load:
 * a card already open when the page was opened is on the Decisions page,
 * and the next republish of it brings the prompt.
 */
HtmxElement *
clawt_web_verify_slot_new(const gchar *page)
{
    HtmxDiv *slot = htmx_div_new();
    g_autofree gchar *escaped = g_uri_escape_string(page != NULL ? page : "",
                                                    NULL, FALSE);
    g_autofree gchar *url = g_strdup_printf("/verify/prompt?page=%s",
                                            escaped);

    htmx_element_set_id(HTMX_ELEMENT(slot), CLAWT_WEB_VERIFY_SLOT_ID);
    htmx_element_set_attribute(HTMX_ELEMENT(slot), "hx-get", url);
    htmx_element_set_attribute(HTMX_ELEMENT(slot), "hx-trigger", "sse:verify");
    htmx_element_set_attribute(HTMX_ELEMENT(slot), "hx-swap", "outerHTML");

    return HTMX_ELEMENT(slot);
}

/*
 * The slot for the calls that are on.  A page carries it empty and it asks
 * for itself once loaded, so that no page waits on one more request; what
 * /calls answers is this slot again, filled, and listening only for `call`
 * events -- `load` in there would ask for ever.
 */
HtmxElement *
clawt_web_calls_slot_new(const gchar *trigger)
{
    HtmxDiv *slot = htmx_div_new();

    htmx_element_set_id(HTMX_ELEMENT(slot), "calls");
    htmx_element_set_attribute(HTMX_ELEMENT(slot), "hx-get", "/calls");
    htmx_element_set_attribute(HTMX_ELEMENT(slot), "hx-trigger", trigger);
    htmx_element_set_attribute(HTMX_ELEMENT(slot), "hx-swap", "outerHTML");

    return HTMX_ELEMENT(slot);
}

gchar *
clawt_web_page(ClawtWebApp *app, const gchar *agent_id, ClawtPage view,
               HtmxElement *body, HtmxRequest *request)
{
    g_autoptr(ClawtWebLook) look = clawt_web_look_from_request(request);
    g_autoptr(HtmxBuilder) builder = htmx_builder_new();
    g_autoptr(HtmxDiv) frame = htmx_div_new();
    g_autoptr(HtmxDiv) content = htmx_div_new();
    g_autofree gchar *title = NULL;

    title = (agent_id != NULL)
            ? g_strdup_printf("%s · %s · clawtilla", agent_id,
                              clawt_page_label(view))
            : g_strdup("clawtilla");

    /*
     * Which conversation is being read, so an arrival in it does not
     * accrue a count -- the same rule the GTK client applies from its
     * selected room.  Set before the sidebar is built, because the
     * sidebar is what draws the counts.
     */
    {
        const gchar *peer = NULL;
        const gchar *session = NULL;

        /* The page says which of the agent's conversations it shows. */
        if (request != NULL) {
            peer = htmx_request_get_query_param(request, "with");
            session = htmx_request_get_query_param(request, "session");
        }

        clawt_web_app_set_viewing_chat(
            app, (view == CLAWT_PAGE_CHAT) ? agent_id : NULL, peer, session);
    }

    open_document(builder, title, look);

    htmx_element_add_class(HTMX_ELEMENT(frame), "app");

    /*
     * The drawer's state, and it has to be here rather than inside the
     * sidebar.  The sidebar carries hx-swap="outerHTML" on `sse:fleet`,
     * so anything remembered inside it is thrown away every time an
     * agent changes state -- a drawer built from <details> would shut
     * itself several times a minute on a live fleet.  A checkbox in
     * front of it is untouched by that swap, and a <label for> in the
     * topbar drives it with no script.
     */
    {
        /*
         * No g_autoptr here: clawt_web_add() takes the reference.  With
         * one the object was unreffed twice and freed while still in the
         * tree, so the checkbox rendered as nothing at all -- and the
         * hamburger, three lines away in web-fleet.c, went on being
         * drawn and toggling something that was not there.  A drawer
         * that cannot be opened, from a helper whose ownership differs
         * from the htmx_node_add_child() used beside it.
         */
        HtmxInput *nav = htmx_input_new(HTMX_INPUT_CHECKBOX);

        htmx_element_set_id(HTMX_ELEMENT(nav), "nav-open");
        htmx_element_set_attribute(HTMX_ELEMENT(nav), "aria-label", "Show conversations");
        htmx_element_set_attribute(HTMX_ELEMENT(nav), "aria-controls", "sidebar");
        htmx_element_add_class(HTMX_ELEMENT(nav), "nav-toggle");
        clawt_web_add(frame, nav);
    }

    clawt_web_add(frame, clawt_web_sidebar(app, agent_id, view, look));

    /*
     * Outside #sidebar.  sse:fleet replaces that aside's outerHTML, and a
     * handle inside it would be thrown away with the next agent event,
     * which is the same reason the drawer checkbox lives out here.
     * No g_autoptr: clawt_web_add() takes the reference.
     */
    {
        HtmxDiv *handle = htmx_div_new();

        htmx_element_set_id(HTMX_ELEMENT(handle), "sidebar-resize");
        htmx_element_add_class(HTMX_ELEMENT(handle), "sidebar-resize");
        htmx_element_set_attribute(HTMX_ELEMENT(handle), "role", "separator");
        htmx_element_set_attribute(HTMX_ELEMENT(handle), "tabindex", "0");
        htmx_element_set_attribute(HTMX_ELEMENT(handle), "aria-orientation",
                                   "vertical");
        htmx_element_set_attribute(HTMX_ELEMENT(handle), "aria-valuemin",
                                   "180");
        htmx_element_set_attribute(HTMX_ELEMENT(handle), "aria-valuemax",
                                   "640");
        htmx_element_set_attribute(HTMX_ELEMENT(handle), "aria-valuenow",
                                   "272");
        htmx_element_set_attribute(HTMX_ELEMENT(handle), "aria-label",
                                   "Resize conversations");
        clawt_web_add(frame, handle);
    }

    htmx_element_add_class(HTMX_ELEMENT(content), "content");
    clawt_web_add(content, clawt_web_topbar(app, agent_id, view));

    /*
     * And the section's own page tabs directly under it.
     *
     * In the shell rather than in each body: the Computer page already
     * builds a row of its own for its four sub-views, and a second
     * implementation of the same row is the pair that drifts.  NULL for
     * a section that is a single page.
     */
    {
        HtmxElement *subnav = clawt_web_section_subnav(agent_id, view);

        if (subnav != NULL)
            clawt_web_add(content, subnav);
    }

    /*
     * Under the topbar and over the page, which is where a person looks
     * for a banner -- and inside the content column rather than above
     * the whole frame, so it does not push the agent list down.  That
     * list is navigation and losing a connection is not a reason to move
     * it.  The GTK client puts its AdwBanner in exactly the same place
     * relative to its own header.
     */
    {
        g_autofree gchar *notice = clawt_web_app_connection_notice(app);

        if (notice != NULL) {
            g_autoptr(HtmxDiv) banner = htmx_div_new();

            htmx_element_add_class(HTMX_ELEMENT(banner),
                                   "clawt-connection-banner");
            clawt_web_add(HTMX_ELEMENT(banner),
                          clawt_web_text(notice, NULL));
            htmx_node_add_child(HTMX_NODE(content), HTMX_NODE(banner));
        }
    }

    /* A call goes on whatever page is read. */
    clawt_web_add(content, clawt_web_calls_slot_new("load, sse:call"));

    if (body != NULL) {
        restore_refused_form(body, request);
        htmx_node_add_child(HTMX_NODE(content), HTMX_NODE(body));
    }

    htmx_node_add_child(HTMX_NODE(frame), HTMX_NODE(content));

    /*
     * Outside the content and the sidebar, both of which are swapped
     * whole on fleet events: a prompt somebody is comparing emoji in
     * must not vanish because an agent changed state.
     */
    {
        g_autofree gchar *page = g_uuid_string_random();

        clawt_web_add(frame, clawt_web_verify_slot_new(page));
    }

    {
        g_autofree gchar *html = htmx_element_render(HTMX_ELEMENT(frame));

        htmx_builder_raw_html(builder, html);
    }

    close_document(builder);

    return htmx_builder_render(builder);
}

gchar *
clawt_web_shell_page(ClawtWebApp *app, const gchar *title, HtmxElement *body,
                     HtmxRequest *request)
{
    g_autoptr(ClawtWebLook) look = clawt_web_look_from_request(request);
    g_autoptr(HtmxBuilder) builder = htmx_builder_new();
    g_autofree gchar *full = g_strdup_printf("%s · clawtilla",
                                             title != NULL ? title : "");

    (void)app;

    open_document(builder, full, look);

    if (body != NULL) {
        g_autofree gchar *html = NULL;

        restore_refused_form(body, request);
        html = htmx_element_render(HTMX_ELEMENT(body));
        htmx_builder_raw_html(builder, html);
    }

    /*
     * The verification prompt's slot here too: starting a verification
     * answers with one of these pages, and that is the page somebody is
     * looking at when the emoji arrive (VENTURE #716).
     */
    {
        g_autofree gchar *page = g_uuid_string_random();
        g_autoptr(HtmxElement) slot = clawt_web_verify_slot_new(page);
        g_autofree gchar *html = htmx_element_render(slot);

        htmx_builder_raw_html(builder, html);
    }

    close_document(builder);

    return htmx_builder_render(builder);
}

HtmxResponse *
clawt_web_html_response(const gchar *html)
{
    HtmxResponse *response = htmx_response_new_with_content(html);

    htmx_response_set_content_type(response, "text/html; charset=utf-8");

    return response;
}

HtmxResponse *
clawt_web_fragment_response(HtmxElement *element)
{
    g_autofree gchar *html = htmx_element_render(element);

    return clawt_web_html_response(html);
}

HtmxResponse *
clawt_web_redirect(HtmxRequest *request, const gchar *location)
{
    HtmxResponse *response = htmx_response_new();

    if (htmx_request_is_htmx(request)) {
        /*
         * htmx follows a 303 by fetching it and swapping the result into
         * whatever target the element named -- so a whole page would be
         * spliced into a div.  HX-Redirect makes the browser navigate
         * instead, which is what a form that changed the world wants.
         */
        htmx_response_add_header(response, "HX-Redirect", location);
        htmx_response_set_status(response, 200);
        htmx_response_set_content(response, "");

        return response;
    }

    htmx_response_set_status(response, 303);
    htmx_response_add_header(response, "Location", location);

    return response;
}
/* Typed nodes escape names and URLs independently: a destination's label
 * must never become markup, even when its name came from a workspace. */
guint
clawt_web_navigation_result(HtmxElement *list, const gchar *query, const gchar *name,
                  const gchar *detail, const gchar *id, const gchar *url)
{
	g_autofree gchar *search = g_strdup_printf("%s %s %s", name, detail, id);
	g_autoptr(HtmxA) link = NULL;

	if (!clawt_navigation_matches(query, search))
		return 0;
	link = htmx_a_new_with_href(url);
	htmx_element_add_class(HTMX_ELEMENT(link), "navigation-result");
	clawt_web_add(link, clawt_web_text(name, "navigation-name"));
	clawt_web_add(link, clawt_web_text(detail, "muted"));
	htmx_node_add_child(HTMX_NODE(list), HTMX_NODE(link));
	return 1;
}

/* ── Folded requests and the exchange ───────────────────────────── */

gchar *
clawt_web_exchange_url(const gchar *agent_id, const gchar *peer_id,
                       gboolean fragment)
{
    g_autofree gchar *agent = g_uri_escape_string(agent_id != NULL
                                                  ? agent_id : "",
                                                  NULL, FALSE);
    g_autofree gchar *peer = g_uri_escape_string(peer_id != NULL
                                                 ? peer_id : "",
                                                 NULL, FALSE);

    return g_strdup_printf("%s/a/%s/exchange?with=%s",
                           fragment ? "/f" : "", agent, peer);
}

HtmxElement *
clawt_web_fold_element(HtmxElement *body, const gchar *agent_id,
                       const gchar *peer_id, const gchar *message_id,
                       const gchar *text)
{
    g_autoptr(HtmxElement) details = HTMX_ELEMENT(htmx_details_new());
    g_autoptr(HtmxElement) summary = HTMX_ELEMENT(htmx_summary_new());
    g_autoptr(HtmxSpan) line = htmx_span_new();
    g_autoptr(HtmxDiv) actions = htmx_div_new();
    g_autoptr(HtmxButton) less = htmx_button_new_with_label(
        clawt_chat_fold_show_less_label());
    g_autofree gchar *preview = clawt_chat_fold_preview(text);
    g_autofree gchar *page = clawt_web_exchange_url(agent_id, peer_id,
                                                    FALSE);
    g_autofree gchar *panel = clawt_web_exchange_url(agent_id, peer_id,
                                                     TRUE);
    g_autoptr(HtmxA) exchange = htmx_a_new_with_href(page);

    htmx_element_add_class(details, "fold");

    /*
     * An id and hx-preserve, or the request closes on every fleet event:
     * the transcript is swapped whole, and a <details> rebuilt from the
     * server is a closed one.  No id, no preserving -- a message the
     * daemon sent without one simply folds again after a swap.
     */
    if (message_id != NULL && *message_id != '\0') {
        g_autofree gchar *id = g_strdup_printf("fold-%s", message_id);

        htmx_element_set_id(details, id);
        htmx_element_set_attribute(details, "hx-preserve", "true");
    }

    /* the preview is plain text: a body's markdown is shown, not run */
    htmx_element_add_class(HTMX_ELEMENT(line), "fold-preview");
    htmx_node_set_text_content(HTMX_NODE(line), preview);
    htmx_element_add_class(summary, "fold-line");
    htmx_element_set_attribute(summary, "title", "Show the whole request");
    htmx_node_add_child(HTMX_NODE(summary), HTMX_NODE(line));
    htmx_node_add_child(HTMX_NODE(details), HTMX_NODE(summary));

    clawt_web_add(details, body);

    /*
     * "Show less" is a button the page script answers (it closes the
     * <details> around it); with scripting off the summary above still
     * closes it.  type="button" so it is never mistaken for a submit.
     */
    htmx_element_add_class(HTMX_ELEMENT(actions), "fold-actions");
    htmx_element_set_attribute(HTMX_ELEMENT(less), "type", "button");
    htmx_element_add_class(HTMX_ELEMENT(less), "fold-less");
    htmx_node_add_child(HTMX_NODE(actions), HTMX_NODE(less));

    htmx_node_set_text_content(HTMX_NODE(exchange),
                               clawt_chat_fold_view_exchange_label());
    htmx_element_add_class(HTMX_ELEMENT(exchange), "fold-exchange");
    htmx_element_set_attribute(HTMX_ELEMENT(exchange), "hx-get", panel);
    htmx_element_set_attribute(HTMX_ELEMENT(exchange), "hx-target",
                               "#exchange-panel");
    htmx_element_set_attribute(HTMX_ELEMENT(exchange), "hx-swap",
                               "innerHTML");
    htmx_node_add_child(HTMX_NODE(actions), HTMX_NODE(exchange));
    htmx_node_add_child(HTMX_NODE(details), HTMX_NODE(actions));

    return g_steal_pointer(&details);
}

HtmxElement *
clawt_web_exchange_element(JsonArray *exchange, const gchar *agent_id,
                           const gchar *peer_id, gboolean in_panel)
{
    g_autoptr(HtmxDiv) root = htmx_div_new();
    g_autoptr(HtmxDiv) header = htmx_div_new();
    g_autoptr(HtmxElement) list = HTMX_ELEMENT(htmx_ol_new());
    g_autofree gchar *title = clawt_chat_exchange_title(agent_id, peer_id);
    guint length = (exchange != NULL) ? json_array_get_length(exchange) : 0;
    guint i;

    htmx_element_add_class(HTMX_ELEMENT(root), "exchange");
    htmx_element_set_attribute(HTMX_ELEMENT(root), "role", "dialog");
    htmx_element_set_attribute(HTMX_ELEMENT(root), "aria-label", title);
    htmx_element_add_class(HTMX_ELEMENT(header), "exchange-head");
    clawt_web_add(header, clawt_web_section_title(title));

    if (in_panel) {
        g_autoptr(HtmxButton) close = htmx_button_new_with_label("Close");

        htmx_element_set_attribute(HTMX_ELEMENT(close), "type", "button");
        htmx_element_add_class(HTMX_ELEMENT(close), "exchange-close");
        htmx_node_add_child(HTMX_NODE(header), HTMX_NODE(close));
    } else {
        g_autofree gchar *escaped_agent = g_uri_escape_string(
            agent_id != NULL ? agent_id : "", NULL, FALSE);
        g_autofree gchar *escaped_peer = g_uri_escape_string(
            peer_id != NULL ? peer_id : "", NULL, FALSE);
        g_autofree gchar *back = g_strdup_printf("/a/%s/chat?with=%s",
                                                 escaped_agent, escaped_peer);
        g_autoptr(HtmxA) link = htmx_a_new_with_href(back);

        htmx_node_set_text_content(HTMX_NODE(link),
                                   "Back to the conversation");
        htmx_node_add_child(HTMX_NODE(header), HTMX_NODE(link));
    }

    htmx_node_add_child(HTMX_NODE(root), HTMX_NODE(header));

    if (length == 0) {
        clawt_web_add(root, clawt_web_text(
            "Nothing between them in this conversation's recent history.",
            "muted"));

        return HTMX_ELEMENT(g_steal_pointer(&root));
    }

    htmx_element_add_class(list, "exchange-list");

    for (i = 0; i < length; i++) {
        JsonObject *message = json_array_get_object_element(exchange, i);
        /*
         * Read with json-glib's own guarded readers rather than
         * clawt_web_member(): this renderer is pure, and the test that
         * renders it links no daemon client.
         */
        const gchar *sender = json_object_get_string_member_with_default(
            message, "sender", "?");
        gint64 ts = json_object_get_int_member_with_default(message, "ts",
                                                            0);
        g_autoptr(GDateTime) at = (ts > 0)
            ? g_date_time_new_from_unix_local(ts) : NULL;
        g_autofree gchar *when = clawt_chat_time_label(at);
        g_autofree gchar *html = clawt_markdown_to_html(
            json_object_get_string_member_with_default(message, "body",
                                                       ""));
        g_autofree gchar *who_text = (when != NULL)
            ? g_strdup_printf("%s · %s", sender, when) : g_strdup(sender);
        g_autoptr(HtmxElement) item = HTMX_ELEMENT(htmx_li_new());
        g_autoptr(HtmxDiv) who = htmx_div_new();
        g_autoptr(HtmxDiv) text = htmx_div_new();

        /* the peer's requests set apart from this agent's answers */
        htmx_element_add_class(item, g_strcmp0(sender, peer_id) == 0
                                     ? "exchange-request"
                                     : "exchange-answer");
        htmx_element_add_class(HTMX_ELEMENT(who), "exchange-who");
        htmx_node_set_text_content(HTMX_NODE(who), who_text);
        htmx_element_add_class(HTMX_ELEMENT(text), "msg-body");
        htmx_node_set_html_content(HTMX_NODE(text), html);
        htmx_node_add_child(HTMX_NODE(item), HTMX_NODE(who));
        htmx_node_add_child(HTMX_NODE(item), HTMX_NODE(text));
        htmx_node_add_child(HTMX_NODE(list), HTMX_NODE(item));
    }

    htmx_node_add_child(HTMX_NODE(root), HTMX_NODE(list));

    return HTMX_ELEMENT(g_steal_pointer(&root));
}

/* ── The web app manifest ────────────────────────────────────────── */

gchar *
clawt_web_manifest_json(void)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) root = NULL;
    static const struct {
        const gchar *src;
        const gchar *sizes;
        const gchar *purpose;
    } icons[] = {
        { "/static/icons/clawtilla-192.png", "192x192", "any" },
        { "/static/icons/clawtilla-512.png", "512x512", "any" },
        { "/static/icons/clawtilla-512.png", "512x512", "maskable" },
    };
    guint i;

    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, "clawtilla");
    json_builder_set_member_name(builder, "short_name");
    json_builder_add_string_value(builder, "clawtilla");
    json_builder_set_member_name(builder, "description");
    json_builder_add_string_value(builder,
        "The clawtilla fleet: agents, rooms and their computers");

    /*
     * Root-relative, never an absolute URL: the client is reached at
     * the loopback, a tailnet address and whatever a proxy calls it, and
     * the manifest must be right at each.  The id is fixed so an
     * installed app survives a change of start page.
     */
    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, "/");
    json_builder_set_member_name(builder, "start_url");
    json_builder_add_string_value(builder, "/");
    json_builder_set_member_name(builder, "scope");
    json_builder_add_string_value(builder, "/");
    json_builder_set_member_name(builder, "display");
    json_builder_add_string_value(builder, "standalone");

    /* the light canvas, as the stylesheet's :root spells it */
    json_builder_set_member_name(builder, "background_color");
    json_builder_add_string_value(builder, "#FBFBFA");
    json_builder_set_member_name(builder, "theme_color");
    json_builder_add_string_value(builder, "#FBFBFA");

    json_builder_set_member_name(builder, "icons");
    json_builder_begin_array(builder);

    for (i = 0; i < G_N_ELEMENTS(icons); i++) {
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "src");
        json_builder_add_string_value(builder, icons[i].src);
        json_builder_set_member_name(builder, "sizes");
        json_builder_add_string_value(builder, icons[i].sizes);
        json_builder_set_member_name(builder, "type");
        json_builder_add_string_value(builder, "image/png");
        json_builder_set_member_name(builder, "purpose");
        json_builder_add_string_value(builder, icons[i].purpose);
        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);
    json_builder_end_object(builder);

    root = json_builder_get_root(builder);
    json_generator_set_root(generator, root);
    json_generator_set_pretty(generator, TRUE);

    return json_generator_to_data(generator, NULL);
}

HtmxResponse *
clawt_web_manifest_response(void)
{
    g_autofree gchar *json = clawt_web_manifest_json();
    HtmxResponse *response = htmx_response_new_with_content(json);

    htmx_response_set_content_type(response, CLAWT_WEB_MANIFEST_TYPE);

    /*
     * An hour: long enough that a phone does not re-ask on every page,
     * short enough that an upgraded client's manifest is seen the same
     * day.
     */
    htmx_response_add_header(response, "Cache-Control", "max-age=3600");

    return response;
}

/* Here, not with the inbox: the card in a room draws the same button. */
HtmxElement *
clawt_web_decision_reveal(const gchar *id)
{
    g_autoptr(HtmxForm) form = clawt_web_form("/decisions/reveal");
    g_autoptr(HtmxButton) show = clawt_web_button(CLAWT_DECISION_REVEAL_LABEL,
                                                  "default");

    htmx_element_add_class(HTMX_ELEMENT(form), "decision-reveal");
    htmx_element_set_attribute(HTMX_ELEMENT(show), "type", "submit");
    clawt_web_add(form, clawt_web_hidden("decision", id));
    htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(show));

    return HTMX_ELEMENT(g_steal_pointer(&form));
}

/*
 * One decision, drawn inline in the room it was asked from.
 *
 * The same record the inbox lists, through the same library sentences
 * (clawt_decision_default_text(), clawt_decision_outcome_text()), so a
 * person who answered on one page reads the same words on the other.
 * The form swaps only the card: the answer comes back as this card,
 * redrawn from the daemon's reply -- settled, or still open with the
 * refusal written into it -- and the transcript's own refresh on the
 * fleet event that follows draws the same thing again.
 */
HtmxElement *
clawt_web_decision_inline(JsonObject *object, const gchar *notice)
{
    g_autoptr(HtmxDiv) card = htmx_div_new();
    g_autoptr(ClawtDecision) decision = clawt_decision_new_from_object(object);
    g_autofree gchar *who = NULL;
    g_autofree gchar *dom_id = NULL;
    const gchar * const *options;
    guint i;

    htmx_element_add_class(HTMX_ELEMENT(card), "decision-inline");

    if (decision == NULL)
        return HTMX_ELEMENT(g_steal_pointer(&card));

    /* an id the swap can find again; the uuid is daemon data, so escaped */
    dom_id = g_strdup_printf("decision-%s", clawt_decision_get_id(decision));
    htmx_element_set_id(HTMX_ELEMENT(card), dom_id);

    who = g_strdup_printf("%s asks", clawt_decision_get_agent(decision));
    clawt_web_add(card, clawt_web_text(who, "small muted"));

    /* Who it was put to first, as the inbox says it. */
    {
        g_autofree gchar *routed = clawt_decision_routed_text(decision);

        if (routed != NULL)
            clawt_web_add(card, clawt_web_text(routed, "small muted"));
    }
    clawt_web_add(card, clawt_web_text(clawt_decision_get_question(decision),
                                       "decision-question"));

    if (notice != NULL && *notice != '\0')
        clawt_web_add(card, clawt_web_text(notice, "error"));

    if (clawt_decision_can_reveal(decision))
        clawt_web_add(card, clawt_web_decision_reveal(
                                clawt_decision_get_id(decision)));

    if (clawt_decision_get_state(decision) != CLAWT_DECISION_OPEN) {
        g_autofree gchar *outcome = clawt_decision_outcome_text(decision);

        htmx_element_add_class(HTMX_ELEMENT(card), "decision-inline-settled");
        clawt_web_add(card, clawt_web_text(outcome, "small"));

        return HTMX_ELEMENT(g_steal_pointer(&card));
    }

    options = clawt_decision_get_options(decision);

    if (options == NULL || options[0] == NULL) {
        /*
         * A free-text question cannot be answered with a button; the
         * inbox has the box for it, and says so rather than drawing a
         * card with nothing to press.
         */
        g_autoptr(HtmxA) inbox = htmx_a_new_with_href("/decisions");

        htmx_node_set_text_content(HTMX_NODE(inbox),
                                   "No options offered: answer it in Decisions");
        htmx_node_add_child(HTMX_NODE(card), HTMX_NODE(inbox));
    } else {
        g_autoptr(HtmxForm) form = clawt_web_form("/f/decision/answer");
        g_autoptr(HtmxDiv) buttons = htmx_div_new();

        /*
         * The card, not the page: an answer redraws this one entry and
         * leaves the transcript where the reader had it.  hx-sync drops
         * a second press while the first is in flight and every button
         * goes disabled for the wait -- the client's half of refusing a
         * double tap; the daemon refuses whatever still gets through.
         */
        /*
         * `closest`, not `#id`: the id is daemon data, and a selector
         * built from it is one more thing that would need escaping --
         * one that does not parse makes htmx swap nothing at all.
         */
        htmx_element_set_hx_target(HTMX_ELEMENT(form),
                                   "closest .decision-inline");
        htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
        htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-sync", "this:drop");
        htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-disabled-elt",
                                   "find button");

        clawt_web_add(form, clawt_web_hidden("decision",
                                             clawt_decision_get_id(decision)));
        clawt_web_add(form, clawt_web_hidden("via", CLAWT_DECISION_VIA_CHAT));

        htmx_element_add_class(HTMX_ELEMENT(buttons), "decision-options");

        for (i = 0; options[i] != NULL; i++) {
            g_autoptr(HtmxButton) pick = clawt_web_button(options[i], "default");

            htmx_element_set_attribute(HTMX_ELEMENT(pick), "type", "submit");
            htmx_element_set_attribute(HTMX_ELEMENT(pick), "name", "answer");
            htmx_element_set_attribute(HTMX_ELEMENT(pick), "value", options[i]);
            htmx_node_add_child(HTMX_NODE(buttons), HTMX_NODE(pick));
        }

        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(buttons));
        htmx_node_add_child(HTMX_NODE(card), HTMX_NODE(form));
    }

    {
        g_autofree gchar *fallback = clawt_decision_default_text(decision, NULL);

        if (fallback != NULL)
            clawt_web_add(card, clawt_web_text(fallback, "small muted"));
    }

    return HTMX_ELEMENT(g_steal_pointer(&card));
}

/* ── Connector budget and apps ───────────────────────────────────── */

/* A Save button in a row of its own, as every small form here ends. */
static void
add_save_row(HtmxForm *form)
{
    g_autoptr(HtmxDiv) buttons = htmx_div_new();
    g_autoptr(HtmxButton) save = clawt_web_button("Save", "default");

    htmx_element_add_class(HTMX_ELEMENT(buttons), "btn-row");
    htmx_element_set_attribute(HTMX_ELEMENT(save), "type", "submit");
    htmx_node_add_child(HTMX_NODE(buttons), HTMX_NODE(save));
    htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(buttons));
}

/*
 * The connector's own result budget, -1 for the fleet's and 0 for none,
 * with what that comes to beside it -- libclawt's label, so every client
 * says "64 KB" the same way.
 */
HtmxElement *
clawt_web_budget_form(const gchar *escaped, gint64 own,
                      const gchar *effective)
{
    g_autofree gchar *action = g_strdup_printf(
        "/settings/connectors/%s/budget", escaped);
    g_autoptr(HtmxForm) form = clawt_web_form(action);
    g_autofree gchar *value = g_strdup_printf("%" G_GINT64_FORMAT, own);
    g_autofree gchar *line = g_strdup_printf(
        "Now: %s. The most of one tool result the agent is shown, in "
        "bytes; a bigger one is trimmed, announced at both ends and kept "
        "whole for clawtilla_mcp_result_query. -1 uses the fleet's "
        "budget, 0 means none.", effective != NULL ? effective : "?");

    htmx_element_add_class(HTMX_ELEMENT(form), "budget-form");
    clawt_web_add(form, clawt_web_field("Result budget (bytes)",
                                        "max_result_bytes", value, "-1"));
    clawt_web_add(form, clawt_web_text(line, "small muted"));
    add_save_row(form);
    clawt_web_form_track(form);

    return HTMX_ELEMENT(g_steal_pointer(&form));
}

/*
 * "Show its apps in chat": an MCP server's own view for a tool, drawn in
 * a sandboxed frame in the conversation when somebody opens it.
 */
HtmxElement *
clawt_web_apps_form(const gchar *escaped, gboolean on)
{
    g_autofree gchar *action = g_strdup_printf(
        "/settings/connectors/%s/apps", escaped);
    g_autoptr(HtmxForm) form = clawt_web_form(action);

    htmx_element_add_class(HTMX_ELEMENT(form), "apps-form");
    clawt_web_add(form, clawt_web_switch_field(
        "Show its apps in chat", "show_apps",
        "When one of its tools ships an interactive view, the call appears "
        "in the conversation as an app you can open. It runs in a sandboxed "
        "frame with no access to this page; it is the server's own code, "
        "and may tell the server what it is shown, which is why this is off "
        "until you turn it on.", on));
    add_save_row(form);
    clawt_web_form_track(form);

    return HTMX_ELEMENT(g_steal_pointer(&form));
}

/* The fleet's budget, for every connector that does not set its own. */
HtmxElement *
clawt_web_fleet_budget(gint64 value)
{
    g_autoptr(HtmxForm) form = clawt_web_form(
        "/settings/connectors/directory-thresholds");
    g_autofree gchar *text = g_strdup_printf("%" G_GINT64_FORMAT, value);
    g_autofree gchar *fallback = g_strdup_printf(
        "%" G_GINT64_FORMAT, clawt_mcp_result_default_budget());

    htmx_element_add_class(HTMX_ELEMENT(form), "fleet-budget");
    clawt_web_add(form, clawt_web_field(
        "Result budget for every connector (bytes, 0 for none)",
        "max_result_bytes", text, fallback));
    add_save_row(form);
    clawt_web_form_track(form);

    return HTMX_ELEMENT(g_steal_pointer(&form));
}

/* ── Steps, and MCP apps in the transcript ───────────────────────── */

HtmxElement *
clawt_web_app_card(const gchar *agent_id, const gchar *app_id,
                   const gchar *text)
{
    g_autoptr(HtmxDiv) card = htmx_div_new();
    g_autoptr(HtmxDiv) body = htmx_div_new();
    g_autoptr(HtmxButton) open = clawt_web_button("Open app", "default");
    g_autofree gchar *path = NULL;
    g_autofree gchar *frame = NULL;
    g_autofree gchar *card_id = NULL;
    g_autofree gchar *body_id = NULL;
    g_autofree gchar *target = NULL;

    htmx_element_add_class(HTMX_ELEMENT(card), "turn-step");
    htmx_element_add_class(HTMX_ELEMENT(card), "app-card");
    clawt_web_add(card, clawt_web_text(text != NULL ? text : "App",
                                       "app-title"));

    /* An id that is not one of ours is drawn as text, never as a URL. */
    if (agent_id == NULL || !clawt_mcp_app_id_is_valid(app_id)) {
        clawt_web_add(card, clawt_web_text("This app cannot be opened.",
                                           "small muted"));
        return HTMX_ELEMENT(g_steal_pointer(&card));
    }

    path = clawt_mcp_app_web_path(agent_id, app_id);
    frame = g_strconcat(path, "/frame", NULL);
    card_id = g_strconcat("app-", app_id, NULL);
    body_id = g_strconcat("app-body-", app_id, NULL);
    target = g_strconcat("#", body_id, NULL);

    /*
     * Kept across transcript swaps: htmx replaces the transcript whole on
     * every fleet event, and an app somebody is using would close under
     * them.  The id makes the card the same element in the next swap.
     */
    htmx_element_set_id(HTMX_ELEMENT(card), card_id);
    htmx_element_set_attribute(HTMX_ELEMENT(card), "hx-preserve", "true");

    htmx_element_add_class(HTMX_ELEMENT(body), "app-body");
    htmx_element_set_id(HTMX_ELEMENT(body), body_id);

    /*
     * A button, not a frame: the page fetches nothing at load, and the
     * view is fetched only when somebody asks for it.
     */
    htmx_element_add_class(HTMX_ELEMENT(open), "app-open");
    htmx_element_set_attribute(HTMX_ELEMENT(open), "hx-get", frame);
    htmx_element_set_attribute(HTMX_ELEMENT(open), "hx-target", target);
    htmx_element_set_attribute(HTMX_ELEMENT(open), "hx-swap", "innerHTML");
    htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(open));

    {
        g_autoptr(HtmxA) page = htmx_a_new_with_href(path);

        htmx_element_add_class(HTMX_ELEMENT(page), "small");
        htmx_node_set_text_content(HTMX_NODE(page), "Open on its own page");
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(page));
    }

    htmx_node_add_child(HTMX_NODE(card), HTMX_NODE(body));

    return HTMX_ELEMENT(g_steal_pointer(&card));
}

static gchar *
member_json(JsonObject *object, const gchar *name)
{
    if (object == NULL || !json_object_has_member(object, name))
        return NULL;

    return json_to_string(json_object_get_member(object, name), FALSE);
}

HtmxElement *
clawt_web_app_frame(JsonObject *app)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    const gchar *document = NULL;
    const gchar *title = NULL;
    const gchar *tool = NULL;
    const gchar *connector = NULL;
    const gchar *blocked = NULL;
    g_autofree gchar *source = NULL;

    htmx_element_add_class(HTMX_ELEMENT(box), "app-frame");

    if (app != NULL) {
        document = json_object_get_string_member_with_default(app, "document",
                                                              NULL);
        title = json_object_get_string_member_with_default(app, "title", NULL);
        tool = json_object_get_string_member_with_default(app, "tool", NULL);
        connector = json_object_get_string_member_with_default(
            app, "connector", NULL);
        blocked = json_object_get_string_member_with_default(app, "blocked",
                                                             NULL);
    }

    source = (connector != NULL && tool != NULL)
        ? g_strdup_printf("From %s's %s.", connector, tool)
        : g_strdup(tool != NULL ? tool : "");

    if (document == NULL || *document == '\0') {
        g_autofree gchar *why = g_strdup_printf(
            "This app's view could not be shown: %s.",
            blocked != NULL ? blocked : "it was not kept");

        htmx_element_add_class(HTMX_ELEMENT(box), "app-blocked");
        clawt_web_add(box, clawt_web_text(why, NULL));
        clawt_web_add(box, clawt_web_text(source, "small muted"));

        return HTMX_ELEMENT(g_steal_pointer(&box));
    }

    /*
     * What the page's host bridge hands the view once it says it is
     * ready.  In attributes, which the renderer escapes, rather than in a
     * script element, whose content is raw text a `</script>` in a tool
     * result would end.
     */
    {
        g_autofree gchar *input = member_json(app, "input");
        g_autofree gchar *result = member_json(app, "result");
        const gchar *agent_id = json_object_get_string_member_with_default(
            app, "agent", NULL);
        const gchar *app_id = json_object_get_string_member_with_default(
            app, "id", NULL);

        /*
         * Where the bridge sends the view's own tools/call: this app's
         * route, built only from an id of the shape the daemon makes.
         */
        if (agent_id != NULL && clawt_mcp_app_id_is_valid(app_id)) {
            g_autofree gchar *path = clawt_mcp_app_web_path(agent_id, app_id);
            g_autofree gchar *call = g_strconcat(path, "/call", NULL);

            htmx_element_set_attribute(HTMX_ELEMENT(box), "data-app-call",
                                       call);
        }

        if (input != NULL)
            htmx_element_set_attribute(HTMX_ELEMENT(box), "data-app-input",
                                       input);

        if (result != NULL)
            htmx_element_set_attribute(HTMX_ELEMENT(box), "data-app-result",
                                       result);
    }

    {
        g_autoptr(HtmxIframe) frame = htmx_iframe_new();

        /*
         * Exactly this sandbox and nothing more: scripts, and an opaque
         * origin -- no allow-same-origin, so the view cannot reach this
         * page, its cookies or the fleet it drives; no forms, popups or
         * top navigation; and no `allow` attribute, so no device either.
         * The document is the daemon's, its policy the first element.
         */
        htmx_element_add_class(HTMX_ELEMENT(frame), "app-view");
        htmx_iframe_set_sandbox(frame, CLAWT_MCP_APP_IFRAME_SANDBOX);
        htmx_iframe_set_srcdoc(frame, document);
        htmx_element_set_attribute(HTMX_ELEMENT(frame), "referrerpolicy",
                                   "no-referrer");
        htmx_element_set_attribute(HTMX_ELEMENT(frame), "title",
                                   title != NULL ? title
                                   : (tool != NULL ? tool : "MCP app"));
        htmx_element_set_attribute(HTMX_ELEMENT(frame), "loading", "lazy");
        htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(frame));
    }

    if (app != NULL && json_object_has_member(app, "refused") &&
        JSON_NODE_HOLDS_ARRAY(json_object_get_member(app, "refused"))) {
        JsonArray *refused = json_object_get_array_member(app, "refused");
        g_autoptr(GString) list = g_string_new(NULL);
        guint i;

        for (i = 0; i < json_array_get_length(refused); i++) {
            JsonNode *node = json_array_get_element(refused, i);

            if (!JSON_NODE_HOLDS_VALUE(node) ||
                json_node_get_value_type(node) != G_TYPE_STRING)
                continue;

            if (list->len > 0)
                g_string_append(list, ", ");

            g_string_append(list, json_node_get_string(node));
        }

        if (list->len > 0) {
            g_autofree gchar *note = g_strdup_printf(
                "Not allowed to reach: %s.", list->str);

            clawt_web_add(box, clawt_web_text(note, "small muted"));
        }
    }

    {
        g_autofree gchar *note = g_strdup_printf(
            "%s It runs sandboxed, with no access to this page. That does "
            "not keep what it is shown from the server it came from.", source);

        clawt_web_add(box, clawt_web_text(note, "small muted"));
    }

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

/* A JSON-RPC error answer, with @id when the message had one. */
static gchar *
bridge_error(JsonNode *id, gint code, const gchar *message)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) root = NULL;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "jsonrpc");
    json_builder_add_string_value(builder, "2.0");
    json_builder_set_member_name(builder, "id");
    if (id != NULL)
        json_builder_add_value(builder, json_node_copy(id));
    else
        json_builder_add_null_value(builder);
    json_builder_set_member_name(builder, "error");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "code");
    json_builder_add_int_value(builder, code);
    json_builder_set_member_name(builder, "message");
    json_builder_add_string_value(builder, message);
    json_builder_end_object(builder);
    json_builder_end_object(builder);

    root = json_builder_get_root(builder);

    return json_to_string(root, FALSE);
}

gboolean
clawt_web_app_bridge_parse(const gchar  *body,
                           gchar       **tool,
                           JsonNode    **arguments,
                           JsonNode    **id,
                           gchar       **refusal)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(JsonNode) the_id = NULL;
    JsonObject *message;
    JsonObject *params;
    JsonNode *root;
    JsonNode *args;
    const gchar *method;
    const gchar *name;

    *tool = NULL;
    *arguments = NULL;
    *id = NULL;
    *refusal = NULL;

    if (body == NULL || !json_parser_load_from_data(parser, body, -1, NULL) ||
        (root = json_parser_get_root(parser)) == NULL ||
        !JSON_NODE_HOLDS_OBJECT(root) ||
        (message = json_node_get_object(root)) == NULL) {
        *refusal = bridge_error(NULL, -32700, "not a JSON-RPC message");
        return FALSE;
    }

    if (json_object_has_member(message, "id") &&
        JSON_NODE_HOLDS_VALUE(json_object_get_member(message, "id")))
        the_id = json_node_copy(json_object_get_member(message, "id"));

    method = json_object_get_string_member_with_default(message, "method",
                                                        "");

    /*
     * The two the extension defines and clawtilla decided against, named
     * so the view can say why: nothing in a view writes into a
     * conversation, and nothing in it sends the person to an address of
     * its choosing -- the frame has no popups for the same reason.
     */
    if (g_strcmp0(method, "ui/message") == 0) {
        *refusal = bridge_error(the_id, -32601, "clawtilla does not let an "
                                "app write into the conversation");
        return FALSE;
    }

    if (g_strcmp0(method, "ui/open-link") == 0) {
        *refusal = bridge_error(the_id, -32601, "clawtilla does not open "
                                "links for an app; show the address so the "
                                "person can copy it");
        return FALSE;
    }

    if (g_strcmp0(method, "tools/call") != 0) {
        *refusal = bridge_error(the_id, -32601, "not supported by clawtilla");
        return FALSE;
    }

    if (the_id == NULL) {
        *refusal = bridge_error(NULL, -32600, "a call needs an id to be "
                                "answered");
        return FALSE;
    }

    params = (json_object_has_member(message, "params") &&
              JSON_NODE_HOLDS_OBJECT(json_object_get_member(message,
                                                            "params")))
        ? json_object_get_object_member(message, "params") : NULL;
    name = (params != NULL)
        ? json_object_get_string_member_with_default(params, "name", NULL)
        : NULL;

    if (name == NULL || *name == '\0') {
        *refusal = bridge_error(the_id, -32602, "a call names a tool");
        return FALSE;
    }

    args = json_object_has_member(params, "arguments")
        ? json_object_get_member(params, "arguments") : NULL;

    if (args != NULL && !JSON_NODE_HOLDS_OBJECT(args) &&
        !JSON_NODE_HOLDS_NULL(args)) {
        *refusal = bridge_error(the_id, -32602, "a call's arguments are an "
                                "object");
        return FALSE;
    }

    *tool = g_strdup(name);
    *arguments = (args != NULL && JSON_NODE_HOLDS_OBJECT(args))
        ? json_node_copy(args) : NULL;
    *id = g_steal_pointer(&the_id);

    return TRUE;
}

gchar *
clawt_web_app_bridge_response(JsonNode    *id,
                              JsonObject  *result,
                              const gchar *error)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonNode) root = NULL;

    if (result == NULL)
        return bridge_error(id, -32603, error != NULL ? error
                                                      : "the call failed");

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "jsonrpc");
    json_builder_add_string_value(builder, "2.0");
    json_builder_set_member_name(builder, "id");
    if (id != NULL)
        json_builder_add_value(builder, json_node_copy(id));
    else
        json_builder_add_null_value(builder);
    json_builder_set_member_name(builder, "result");
    {
        JsonNode *node = json_node_new(JSON_NODE_OBJECT);

        json_node_set_object(node, result);
        json_builder_add_value(builder, node);
    }
    json_builder_end_object(builder);

    root = json_builder_get_root(builder);

    return json_to_string(root, FALSE);
}

HtmxElement *
clawt_web_step_element(ClawtTurnStep *step)
{
    g_autofree gchar *text = clawt_turn_step_summary(step);
    g_autofree gchar *marked = NULL;
    g_autofree gchar *css = NULL;

    if (clawt_turn_step_get_app_id(step) != NULL)
        return clawt_web_app_card(clawt_turn_step_get_agent_id(step),
                                  clawt_turn_step_get_app_id(step),
                                  clawt_turn_step_get_text(step));

    if (clawt_turn_step_get_kind(step) == CLAWT_STEP_THINKING)
        marked = g_strdup_printf("thinking: %s", text);

    /*
     * A trimmed result is a warning beside the tool calls, not backend
     * chatter: the agent saw part of what the tool returned.
     */
    if (clawt_turn_step_get_kind(step) == CLAWT_STEP_STATUS &&
        clawt_mcp_result_is_notice(clawt_turn_step_get_text(step)))
        css = g_strdup_printf("turn-step %s trimmed-notice",
                              clawt_turn_step_tone(step));
    else
        css = g_strdup_printf("turn-step %s", clawt_turn_step_tone(step));

    return HTMX_ELEMENT(clawt_web_text(marked != NULL ? marked : text, css));
}

/* ── Drop-downs over libclawt's fixed lists (0.51.3) ─────────────── */

/* A select from parallel value and label arrays, then freed. */
static HtmxDiv *
select_from(const gchar *label, const gchar *name, GPtrArray *values,
            GPtrArray *labels, const gchar *current)
{
    g_ptr_array_add(values, NULL);
    g_ptr_array_add(labels, NULL);
    return clawt_web_select_field(label, name,
                                  (const gchar *const *)values->pdata,
                                  (const gchar *const *)labels->pdata,
                                  current);
}

HtmxDiv *
clawt_web_effort_field(const gchar *name, const gchar *current)
{
    g_autoptr(GPtrArray) values = g_ptr_array_new();
    g_autoptr(GPtrArray) labels = g_ptr_array_new();
    guint i;

    for (i = 0; i < clawt_effort_count(); i++) {
        g_ptr_array_add(values, (gpointer)clawt_effort_nth(i));
        g_ptr_array_add(labels, (gpointer)clawt_effort_nth_label(i));
    }
    return select_from("Effort", name, values, labels,
                       current != NULL ? current : "");
}

HtmxDiv *
clawt_web_weekday_field(const gchar *name, const gchar *current)
{
    g_autoptr(GPtrArray) values = g_ptr_array_new();
    g_autoptr(GPtrArray) labels = g_ptr_array_new();
    guint i;

    for (i = 0; i < clawt_weekday_count(); i++) {
        g_ptr_array_add(values, (gpointer)clawt_weekday_nth(i));
        g_ptr_array_add(labels, (gpointer)clawt_weekday_nth_label(i));
    }
    return select_from("Weekday", name, values, labels, current);
}

HtmxDiv *
clawt_web_schedule_field(const gchar *name, const gchar *current)
{
    g_autoptr(GPtrArray) values = g_ptr_array_new();
    g_autoptr(GPtrArray) labels = g_ptr_array_new();
    guint i;

    for (i = 0; i < clawt_schedule_count(); i++) {
        g_ptr_array_add(values, (gpointer)clawt_schedule_nth(i));
        g_ptr_array_add(labels, (gpointer)clawt_schedule_nth_label(i));
    }
    return select_from("Schedule", name, values, labels, current);
}

HtmxDiv *
clawt_web_resolution_field(const gchar *label, const gchar *name,
                           const gchar *current)
{
    g_autoptr(GPtrArray) values = g_ptr_array_new();
    guint i;

    for (i = 0; i < clawt_resolution_count(); i++)
        g_ptr_array_add(values, (gpointer)clawt_resolution_nth(i));
    g_ptr_array_add(values, NULL);
    return clawt_web_select_field(label, name,
                                  (const gchar *const *)values->pdata, NULL,
                                  current);
}

HtmxDiv *
clawt_web_review_by_field(const gchar *name, const gchar *const *agents,
                          gboolean project, const gchar *current)
{
    g_autoptr(GPtrArray) values = g_ptr_array_new();
    g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);
    guint i;

    for (i = 0; i < clawt_review_by_count(); i++) {
        g_ptr_array_add(values, (gpointer)clawt_review_by_nth(i));
        g_ptr_array_add(labels,
                        g_strdup(clawt_review_by_nth_label(i, project)));
    }
    for (i = 0; agents != NULL && agents[i] != NULL; i++) {
        g_ptr_array_add(values, (gpointer)agents[i]);
        g_ptr_array_add(labels, clawt_review_by_agent_label(agents[i]));
    }
    g_ptr_array_add(values, NULL);
    g_ptr_array_add(labels, NULL);
    return clawt_web_select_field("Reviewed by", name,
                                  (const gchar *const *)values->pdata,
                                  (const gchar *const *)labels->pdata,
                                  current != NULL ? current : "");
}

/* ── Reactions (0.83.0) ───────────────────────────────────────────── */

/* The ones the picker offers at a click; anything else by :shortcode:. */
static const gchar *const quick_reactions[] = {
    "\360\237\221\215", "\342\235\244\357\270\217", "\360\237\216\211",
    "\360\237\230\202", "\360\237\221\200", "\342\234\205",
    "\360\237\231\217", "\360\237\221\216"
};

/*
 * A form posting one reaction to /react.  htmx posts it and swaps
 * nothing: `message.reaction` comes back on the stream and the
 * transcript is re-fetched with the rest.  Without JavaScript it is a
 * plain post that comes back to the page.
 */
static HtmxForm *
react_form(const gchar *room, const gchar *message_id)
{
    g_autoptr(HtmxForm) form = htmx_form_new();

    htmx_element_set_attribute(HTMX_ELEMENT(form), "action", "/react");
    htmx_element_set_attribute(HTMX_ELEMENT(form), "method", "post");
    htmx_element_set_hx_post(HTMX_ELEMENT(form), "/react");
    htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "none");
    clawt_web_add(form, htmx_input_new_hidden("room", room));
    clawt_web_add(form, htmx_input_new_hidden("message_id",
                                                        message_id));
    return (HtmxForm *)g_steal_pointer(&form);
}

/*
 * Under a message: a chip per emoji (its count, who in the title; the
 * operator's own outlined, and clicking it takes it back), then the
 * picker -- the quick ones and a :shortcode: field, which the composer's
 * `:` completion also serves (#204).
 */
HtmxElement *
clawt_web_reactions(JsonObject *message, const gchar *room)
{
    const gchar *message_id =
        json_object_get_string_member_with_default(message, "id", NULL);
    g_autoptr(GPtrArray) reactions = clawt_reactions_from_json(
        json_object_get_member(message, "reactions"));
    g_autoptr(GPtrArray) order = g_ptr_array_new();
    g_autoptr(HtmxDiv) bar = htmx_div_new();
    guint i;

    htmx_element_add_class(HTMX_ELEMENT(bar), "msg-reactions");

    /* 1. The chips, in the order each emoji was first put on. */
    for (i = 0; i < reactions->len; i++) {
        const gchar *emoji = clawt_reaction_get_emoji(
            g_ptr_array_index(reactions, i));
        guint j;
        gboolean seen = FALSE;

        for (j = 0; j < order->len; j++)
            if (g_strcmp0(g_ptr_array_index(order, j), emoji) == 0)
                seen = TRUE;
        if (!seen)
            g_ptr_array_add(order, (gpointer)emoji);
    }

    for (i = 0; i < order->len; i++) {
        const gchar *emoji = g_ptr_array_index(order, i);
        g_autoptr(HtmxForm) form = react_form(room, message_id);
        g_autoptr(HtmxButton) chip = NULL;
        g_autoptr(GString) who = g_string_new(NULL);
        g_autofree gchar *label = NULL;
        g_autofree gchar *names = clawt_emoji_describe(emoji);
        g_autofree gchar *title = NULL;
        gboolean mine = FALSE;
        guint count = 0;
        guint j;

        for (j = 0; j < reactions->len; j++) {
            ClawtReaction *r = g_ptr_array_index(reactions, j);

            if (g_strcmp0(clawt_reaction_get_emoji(r), emoji) != 0)
                continue;
            if (who->len > 0)
                g_string_append(who, ", ");
            g_string_append(who, clawt_reaction_get_sender_name(r));
            mine = mine || g_strcmp0(clawt_reaction_get_sender_id(r), "user") == 0;
            count++;
        }

        label = g_strdup_printf("%s %u", emoji, count);
        title = g_strdup_printf("%s%s%s. %s", who->str,
                                names != NULL ? " \342\200\224 " : "",
                                names != NULL ? names : "",
                                mine ? "Click to take yours back."
                                     : "Click to add yours.");
        chip = clawt_web_button(label, NULL);
        htmx_element_set_attribute(HTMX_ELEMENT(chip), "type", "submit");
        htmx_element_set_attribute(HTMX_ELEMENT(chip), "title", title);
        htmx_element_add_class(HTMX_ELEMENT(chip), "react-chip");
        if (mine)
            htmx_element_add_class(HTMX_ELEMENT(chip), "mine");
        clawt_web_add(form, htmx_input_new_hidden("emoji", emoji));
        clawt_web_add(form, htmx_input_new_hidden("op",
                                mine ? "remove" : "add"));
        clawt_web_add(form, g_steal_pointer(&chip));
        clawt_web_add(bar, g_steal_pointer(&form));
    }

    /* 2. The picker: quick emoji, and any one by :shortcode:. */
    {
        g_autoptr(HtmxElement) details = HTMX_ELEMENT(htmx_details_new());
        g_autoptr(HtmxElement) summary = HTMX_ELEMENT(htmx_summary_new());
        g_autoptr(HtmxForm) form = react_form(room, message_id);
        g_autoptr(HtmxInput) field = htmx_input_new_text("emoji_text");
        g_autofree gchar *keep_id = NULL;

        /*
         * Kept across a refresh.  The transcript is swapped whole on
         * every fleet event, and an open picker was swapped for a closed
         * one before anybody could choose (VENTURE #1002).  htmx keeps
         * the element with this id instead of taking the new one; the
         * page script closes it once a reaction has been sent.
         */
        keep_id = g_strdup_printf("react-%s", message_id);
        htmx_element_set_id(details, keep_id);
        htmx_element_set_attribute(details, "hx-preserve", "true");
        htmx_element_add_class(details, "react-picker");
        htmx_node_set_text_content(HTMX_NODE(summary), "+\360\237\231\202");
        htmx_element_set_attribute(summary, "title", "Add a reaction");
        clawt_web_add(details, g_steal_pointer(&summary));
        clawt_web_add(form, htmx_input_new_hidden("op", "add"));

        for (i = 0; i < G_N_ELEMENTS(quick_reactions); i++) {
            g_autoptr(HtmxButton) quick = clawt_web_button(quick_reactions[i], NULL);
            g_autofree gchar *names = clawt_emoji_describe(quick_reactions[i]);

            htmx_element_set_attribute(HTMX_ELEMENT(quick), "type", "submit");
            htmx_element_set_attribute(HTMX_ELEMENT(quick), "name", "emoji");
            htmx_element_set_attribute(HTMX_ELEMENT(quick), "value",
                                       quick_reactions[i]);
            if (names != NULL)
                htmx_element_set_attribute(HTMX_ELEMENT(quick), "title", names);
            clawt_web_add(form, g_steal_pointer(&quick));
        }

        htmx_element_set_attribute(HTMX_ELEMENT(field), "placeholder", ":shortcode:");
        htmx_element_set_attribute(HTMX_ELEMENT(field), "aria-label",
                                   "React with an emoji or a :shortcode:");
        htmx_element_add_class(HTMX_ELEMENT(field), "emoji-field");
        clawt_web_add(form, g_steal_pointer(&field));
        clawt_web_add(details, g_steal_pointer(&form));
        clawt_web_add(bar, g_steal_pointer(&details));
    }

    return HTMX_ELEMENT(g_steal_pointer(&bar));
}

HtmxElement *
clawt_web_emoji_rows(const gchar *query)
{
    g_autoptr(HtmxDiv) rows = htmx_div_new();
    g_autoptr(GPtrArray) choices = NULL;
    guint i;

    if (query == NULL || strlen(query) < CLAWT_EMOJI_COMPLETE_MIN)
        return HTMX_ELEMENT(g_steal_pointer(&rows));

    choices = clawt_emoji_complete(query, 0);
    for (i = 0; i < choices->len; i++) {
        const LcEmojiInfo *info = g_ptr_array_index(choices, i);
        g_autofree gchar *label = clawt_emoji_choice_label(info);
        g_autoptr(HtmxButton) item = htmx_button_new_with_label(label);

        htmx_element_add_class(HTMX_ELEMENT(item), "slash-item");
        htmx_element_add_class(HTMX_ELEMENT(item), "emoji-item");
        htmx_element_set_attribute(HTMX_ELEMENT(item), "type", "button");
        htmx_element_set_attribute(HTMX_ELEMENT(item), "data-emoji",
                                   lc_emoji_info_get_glyph(info));
        clawt_web_add(rows, g_steal_pointer(&item));
    }
    return HTMX_ELEMENT(g_steal_pointer(&rows));
}
