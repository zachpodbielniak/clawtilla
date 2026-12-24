/*
 * web-chat.c - The transcript and the composer
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Markdown is rendered through clawt_markdown_to_pango()'s sibling for
 * HTML, clawt_markdown_to_html() -- the same walk over the same
 * document, emitting the other vocabulary, so a construct cannot render
 * in one client and vanish in the other.
 *
 * That is the one place in this client where markup is set rather than
 * text, and it is safe for the same reason the GTK client's is: the
 * renderer emits markup only for the structure cmark found and escapes
 * every literal on the way out, so a reply containing "<script>" -- a
 * thing an agent can be talked into writing, and this client serves it
 * to a browser -- arrives as those characters on the page.  See
 * set_body() below.
 */

#include "web-pages.h"

#include <string.h>

/* ── The transcript ──────────────────────────────────────────────── */

/*
 * The `clawt:<id>` entries in an attachment block, and the prose without
 * it.
 *
 * The marker is CLAWT_ATTACHMENT_MARKER, from libclawt, so this client
 * and the GTK one recognise the same line -- one that spelled it
 * differently would draw no attachments and say nothing about why.
 *
 * Returns: (transfer full) (nullable) (element-type utf8): the ids
 */
static GPtrArray *
attachment_ids(const gchar *body, gchar **out_prose)
{
    g_autoptr(GPtrArray) refs = NULL;
    GPtrArray *ids = NULL;
    guint i;

    *out_prose = NULL;

    if (body == NULL || strstr(body, CLAWT_ATTACHMENT_MARKER) == NULL)
        return NULL;

    /*
     * The shared reader, which attachment.list and the libregnum client
     * use too: one ref per item, the daemon's copy preferred.  Only ids
     * are drawn here -- a host path opens on the daemon's machine, and
     * this page may be read anywhere.
     */
    refs = clawt_attachment_refs_parse(body);

    for (i = 0; i < refs->len; i++) {
        ClawtAttachmentRef *ref = g_ptr_array_index(refs, i);

        if (!ref->daemon_copy)
            continue;

        if (ids == NULL)
            ids = g_ptr_array_new_with_free_func(g_free);

        g_ptr_array_add(ids, g_strdup(ref->value));
    }

    *out_prose = clawt_attachment_prose(body);

    return ids;
}

/*
 * The type a file is served as when it is a picture, from its name, or
 * NULL when it is not one.  One table for both questions, and in either
 * case: SHOT.PNG was drawn as a picture and served as a JPEG, and an
 * upper-case .SVG served so does not draw at all (VENTURE #1002).
 */
static const gchar *
image_type(const gchar *name)
{
    static const struct {
        const gchar *extension;
        const gchar *type;
    } images[] = {
        { ".png", "image/png" },   { ".jpg", "image/jpeg" },
        { ".jpeg", "image/jpeg" }, { ".gif", "image/gif" },
        { ".webp", "image/webp" }, { ".bmp", "image/bmp" },
        { ".svg", "image/svg+xml" },
    };
    g_autofree gchar *lowered = g_ascii_strdown(name, -1);
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(images); i++) {
        if (g_str_has_suffix(lowered, images[i].extension))
            return images[i].type;
    }

    return NULL;
}

/*
 * One file, as a picture or as a link.
 *
 * Both point at /f/attachment/<id>, which streams the bytes from the
 * daemon: the browser may be on another machine, so a filesystem path
 * would render as a broken image rather than as an unsupported setup.
 */
static HtmxElement *
attachment_element(const gchar *id)
{
    g_autofree gchar *escaped = g_uri_escape_string(id, NULL, FALSE);
    g_autofree gchar *url = g_strdup_printf("/f/attachment/%s", escaped);
    g_autofree gchar *name = NULL;
    const gchar *dash = strchr(id, '-');

    name = g_strdup((dash != NULL && dash[1] != '\0') ? dash + 1 : id);

    if (image_type(name) != NULL) {
        g_autoptr(HtmxImg) picture = htmx_img_new_with_src(url, name);

        htmx_element_add_class(HTMX_ELEMENT(picture), "attachment-image");
        htmx_element_set_attribute(HTMX_ELEMENT(picture), "loading", "lazy");

        return HTMX_ELEMENT(g_steal_pointer(&picture));
    }

    {
        g_autoptr(HtmxA) link = htmx_a_new_with_href(url);

        htmx_element_add_class(HTMX_ELEMENT(link), "attachment-file");
        htmx_element_set_attribute(HTMX_ELEMENT(link), "download", name);
        htmx_node_set_text_content(HTMX_NODE(link), name);

        return HTMX_ELEMENT(g_steal_pointer(&link));
    }
}

/*
 * "Today", "Yesterday" or a weekday, between two rules.
 *
 * The label comes from libclawt so this and the GTK client cannot answer
 * the same date differently.
 */
static HtmxElement *
day_divider(gint64 ts)
{
    g_autoptr(HtmxDiv) row = htmx_div_new();
    g_autoptr(HtmxSpan) label = htmx_span_new();
    g_autoptr(GDateTime) when = (ts > 0)
        ? g_date_time_new_from_unix_local(ts)
        : g_date_time_new_now_local();
    g_autofree gchar *text = clawt_chat_day_label(when, NULL);

    htmx_element_add_class(HTMX_ELEMENT(row), "day-divider");
    htmx_node_set_text_content(HTMX_NODE(label), text);
    htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(label));

    return HTMX_ELEMENT(g_steal_pointer(&row));
}


/*
 * The rendered body -- the only markup this client sets rather than
 * escapes.
 *
 * Everywhere else builds elements from htmx-glib's typed classes, which
 * escape, because agent names, descriptions and message bodies were
 * written by a person or a model.  A message body is the exception, and
 * it is one because rendering markdown *is* producing markup: there is
 * no typed-element route to bold text that an agent asked for.
 *
 * What makes it safe is that the markup is not the agent's.
 * clawt_markdown_to_html() emits tags only for the structure cmark
 * identified and puts every literal through g_markup_escape_text() on
 * the way out, so the parser never sees a character an agent wrote.  It
 * emits no <a href>, no <img src> and no style attribute, so there is no
 * URL or CSS from a model to filter either.  tests/test-markdown.c
 * throws the obvious attempts at it and asserts on what comes back.
 *
 * If that function ever grows a path that passes text through unescaped,
 * this line is where it reaches a browser.
 */
static void
set_body(HtmxNode *node, const gchar *markdown)
{
    g_autofree gchar *html = clawt_markdown_to_html(markdown);

    htmx_node_set_html_content(node, html);
}

/*
 * Where a round of a group room starts, with clawt_round_label() --
 * the GTK and libregnum transcripts draw the same words.
 */
static HtmxElement *
round_divider(gint64 round)
{
    g_autoptr(HtmxDiv) row = htmx_div_new();
    g_autoptr(HtmxSpan) label = htmx_span_new();
    g_autofree gchar *text = clawt_round_label((guint)round);

    htmx_element_add_class(HTMX_ELEMENT(row), "round-divider");
    htmx_element_set_attribute(HTMX_ELEMENT(row), "title",
        "A round starts at each message from a person, a routine or a "
        "trigger. Within one thread of replies a member answers once.");
    htmx_node_set_text_content(HTMX_NODE(label), text);
    htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(label));

    return HTMX_ELEMENT(g_steal_pointer(&row));
}

/*
 * A change note: an agent's configuration changed by somebody else, as
 * one quiet row -- libclawt's icon for the kind, then the note's lines.
 * Not a message: nobody said it, so it has no face and no name.
 */
static HtmxElement *
change_note_element(JsonObject *message)
{
    g_autoptr(HtmxDiv) row = htmx_div_new();
    g_autoptr(HtmxSpan) icon = htmx_span_new();
    g_autoptr(HtmxSpan) text = htmx_span_new();
    ClawtChangeKind kind = CLAWT_CHANGE_SETTING;

    (void)clawt_change_kind_from_nick(
        clawt_web_member(message, "change", NULL), &kind);

    htmx_element_add_class(HTMX_ELEMENT(row), "change-note");
    htmx_element_add_class(HTMX_ELEMENT(icon), "change-icon");
    htmx_element_set_attribute(HTMX_ELEMENT(icon), "title",
                               clawt_change_kind_label(kind));
    htmx_node_set_text_content(HTMX_NODE(icon), clawt_change_kind_icon(kind));
    htmx_node_set_text_content(HTMX_NODE(text),
                               clawt_web_member(message, "body", ""));
    clawt_web_add(row, g_steal_pointer(&icon));
    clawt_web_add(row, g_steal_pointer(&text));

    return HTMX_ELEMENT(g_steal_pointer(&row));
}

/*
 * "Fork from here" under one message (VENTURE #152): a form posting
 * op=fork to the agent's session route, which opens the new session.
 * A form rather than a script, so it works without JavaScript.
 */
static HtmxElement *
fork_form(const gchar *agent_id, const gchar *room, const gchar *message_id)
{
    g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL, FALSE);
    g_autofree gchar *action = g_strdup_printf("/a/%s/session", escaped);
    g_autoptr(HtmxForm) form = clawt_web_form(action);
    g_autoptr(HtmxButton) button = clawt_web_button("Fork from here", NULL);

    htmx_element_add_class(HTMX_ELEMENT(form), "msg-fork");
    clawt_web_add(form, htmx_input_new_hidden("op", "fork"));
    clawt_web_add(form, htmx_input_new_hidden("room", room));
    clawt_web_add(form, htmx_input_new_hidden("message_id", message_id));
    htmx_element_set_attribute(HTMX_ELEMENT(button), "type", "submit");
    htmx_element_set_attribute(HTMX_ELEMENT(button), "title",
                               "A new session with this conversation up to "
                               "and including this message. The original "
                               "is not changed.");
    htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(button));

    return HTMX_ELEMENT(g_steal_pointer(&form));
}

gchar *
clawt_web_message_anchor(const gchar *message_id)
{
    const gchar *p;

    if (message_id == NULL || *message_id == '\0')
        return NULL;

    /* A message id is daemon data: only the characters ids are made of. */
    for (p = message_id; *p != '\0'; p++) {
        if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
            return NULL;
    }

    return g_strconcat("msg-", message_id, NULL);
}

static HtmxElement *
message_element(JsonObject *message, const gchar *agent_id,
                gboolean has_avatar, gboolean run_start, const gchar *color,
                const gchar *fold_viewer, const gchar *fork_room,
                const gchar *react_room)
{
    const gchar *sender = clawt_web_member(message, "sender", "?");
    const gchar *body = clawt_web_member(message, "body", "");
    const gchar *task = clawt_web_member(message, "task", NULL);
    gint64 ts = clawt_web_member_int(message, "ts", 0);
    gint64 depth = clawt_web_member_int(message, "depth", 0);
    gboolean acknowledged =
        clawt_web_member_int(message, "acknowledged", 0) != 0;
    gint64 merged = clawt_web_member_int(message, "merged", 0);
    const gchar *consult = clawt_message_consult_label(
        (gint)clawt_web_member_int(message, "consult", 0));
    gboolean interrupted =
        clawt_web_member_int(message, "interrupted", 0) != 0;
    /* Steered into the running turn: libreclaw's outcome, or NULL. */
    const gchar *steered = clawt_web_member(message, "steered", NULL);
    /* A cross-talk summary's Flow rooms, space-separated, or NULL. */
    const gchar *crosstalk = clawt_web_member(message, "crosstalk_room", NULL);
    /* A teammate's answer handed back here, and a turn left waiting. */
    const gchar *answer_from = clawt_web_member(message, "answer_from", NULL);
    const gchar *waiting_on = clawt_web_member(message, "waiting_on", NULL);
    gboolean from_user = (g_strcmp0(sender, "user") == 0);
    g_autoptr(HtmxElement) row = HTMX_ELEMENT(htmx_article_new());
    g_autoptr(HtmxDiv) who = htmx_div_new();
    g_autoptr(HtmxDiv) text = htmx_div_new();
    g_autoptr(GDateTime) at = (ts > 0) ? g_date_time_new_from_unix_local(ts)
                                       : NULL;
    /*
     * The clock, not the relative time the activity lists use.
     *
     * The transcript used to render "2m ago" here while the GTK
     * transcript rendered the clock, so one conversation carried two
     * conventions depending on which client it was opened in.  And a
     * relative time rendered on the server is wrong the moment it is
     * sent: nothing re-renders a message that has not changed, so a page
     * left open goes on saying "2m ago" for an hour.
     *
     * clawt_chat_time_label() rather than a format string here, so there
     * is one answer to what a transcript stamp looks like -- the reason
     * is written out beside it.
     */
    g_autofree gchar *when = clawt_chat_time_label(at);

    htmx_element_add_class(row, "msg");
    htmx_element_add_class(row, run_start ? "run-start" : "run-cont");

    /* So a Why? hop can link to this message in its room (#149). */
    {
        g_autofree gchar *anchor = clawt_web_message_anchor(
            clawt_web_member(message, "id", NULL));

        if (anchor != NULL)
            htmx_element_set_id(row, anchor);
    }

    if (from_user)
        htmx_element_add_class(row, "msg-self");

    htmx_element_add_class(HTMX_ELEMENT(who), "msg-who");

    /*
     * One header per run.  Consecutive messages from one sender carry no
     * name and no face, at the same indent, so the left edge of the text
     * is unbroken down the run -- a column of identical faces is noise
     * rather than identity.  The operator's own turns get neither: the
     * bubble already says who is speaking, and a face on every one of
     * your own messages carries no information.
     */
    if (run_start && !from_user) {
        g_autoptr(HtmxSpan) name = htmx_span_new();
        /*
         * The sender's face, not the page's.  @agent_id is whose page
         * this is -- a room page passes the room's id -- so a face built
         * from it gave every member of a room the room's colour, and a
         * notice from clawtilla the agent's picture.  Another sender is
         * drawn from its own id with no picture, the same tone the
         * sidebar gives it (clawt_avatar_tone()).
         */
        gboolean own = (agent_id != NULL &&
                        g_strcmp0(sender, agent_id) == 0);
        const gchar *face_id = own ? agent_id : sender;
        gboolean face_picture = own && has_avatar;
        HtmxElement *face = clawt_web_avatar(sender, face_id, face_picture,
                                             own ? color : NULL,
                                             "msg-avatar");

        /*
         * A face with a real picture behind it opens that picture.
         *
         * Only then: an agent with none draws its initials, and a
         * control offering to enlarge a letter answers nothing on the
         * majority of agents -- which is how an affordance teaches
         * people not to press it.
         *
         * A <button> rather than a click handler on the <img>, because
         * an image is not focusable and this has to be reachable from
         * the keyboard.  The overlay it opens is one element for the
         * whole page, driven from the page-head script: a run header is
         * emitted once per run, so a per-face lightbox would repeat one
         * element id down the length of a conversation.
         */
        if (face_picture) {
            g_autoptr(HtmxButton) zoom = htmx_button_new();
            g_autofree gchar *escaped =
                g_uri_escape_string(face_id, NULL, FALSE);
            g_autofree gchar *url =
                g_strdup_printf("/a/%s/avatar", escaped);

            htmx_element_set_attribute(HTMX_ELEMENT(zoom), "type", "button");
            htmx_element_add_class(HTMX_ELEMENT(zoom), "avatar-zoom");
            htmx_element_set_attribute(HTMX_ELEMENT(zoom), "data-zoom", url);
            htmx_element_set_attribute(HTMX_ELEMENT(zoom), "data-zoom-alt",
                                       sender);
            htmx_element_set_attribute(HTMX_ELEMENT(zoom), "title",
                                       "See this picture larger");
            clawt_web_add(zoom, face);
            htmx_node_add_child(HTMX_NODE(who), HTMX_NODE(zoom));
        } else {
            clawt_web_add(who, face);
        }

        {
            /* another fleet's agent reads as atlas@lab, not its sender id */
            g_autofree gchar *label = clawt_fed_sender_label(sender);
            htmx_node_set_text_content(HTMX_NODE(name), label);
        }
        htmx_node_add_child(HTMX_NODE(who), HTMX_NODE(name));
    }

    if (run_start && when != NULL && *when != '\0') {
        g_autoptr(HtmxSpan) stamp = htmx_span_new();
        g_autofree gchar *dotted = from_user
            ? g_strdup(when)
            : g_strdup_printf(" · %s", when);

        htmx_element_add_class(HTMX_ELEMENT(stamp), "muted");
        htmx_node_set_text_content(HTMX_NODE(stamp), dotted);
        htmx_node_add_child(HTMX_NODE(who), HTMX_NODE(stamp));
    }

    /*
     * A continuation row carries its own time in the gutter, where the
     * face sits on the first row of a run and nothing sits on the rest.
     *
     * The same rule the GTK client applies, for the same reason: a new
     * message inside a run is separated by six pixels more than a
     * paragraph inside one message, which is perceptible and not
     * nameable.  The time says "new message" outright, and the space it
     * uses was already reserved for the avatar.
     */
    if (!run_start && !from_user && when != NULL && *when != '\0') {
        g_autoptr(HtmxSpan) stamp = htmx_span_new();

        htmx_element_add_class(HTMX_ELEMENT(stamp), "msg-time");
        htmx_node_set_text_content(HTMX_NODE(stamp), when);
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(stamp));
    }

    /*
     * The task and the hop depth, which are what turn a transcript into
     * something you can follow.  A delegated reply is otherwise just
     * another line from an agent with no sign of what asked for it, and a
     * hop count climbing towards max_hops is the only visible difference
     * between a conversation and a loop.
     */
    if (task != NULL)
        clawt_web_add(who, clawt_web_badge(task, "info"));

    if (depth > 1) {
        g_autofree gchar *hops =
            g_strdup_printf("%" G_GINT64_FORMAT " hops", depth);

        clawt_web_add(who, clawt_web_badge(hops, "warn"));
    }

    /*
     * A continuation carries no header -- unless it has a task or a hop
     * count on it, which are the two things a reader needs per message
     * rather than per run: a delegated reply is otherwise just another
     * line, and a hop count climbing towards max_hops is the only
     * visible difference between a conversation and a loop.
     */
    /*
     * An answer recorded without waking the agent it answers.  Per
     * message, like the task and the hops: unmarked, an answer the asker
     * never took a turn on reads as having been ignored.
     */
    if (acknowledged) {
        g_autoptr(HtmxSpan) ack = clawt_web_badge(clawt_message_ack_label(),
                                                  "neutral");

        htmx_element_set_attribute(HTMX_ELEMENT(ack), "title",
                                   clawt_message_ack_tooltip());
        clawt_web_add(who, g_steal_pointer(&ack));
    }

    /*
     * A consultation's question or answer: the agent that answered had
     * no tool that acts, which a reader needs before taking the answer
     * as a report of work done.
     */
    if (consult != NULL) {
        g_autoptr(HtmxSpan) mark = clawt_web_badge(consult, "info");

        htmx_element_set_attribute(HTMX_ELEMENT(mark), "title",
                                   clawt_message_consult_tooltip());
        clawt_web_add(who, g_steal_pointer(&mark));
    }

    /*
     * The daemon's notice that a turn was cut short and will not be
     * resumed: a warning badge, and the body in a box of its own so it
     * reads as a statement about the conversation, not one more line.
     */
    if (interrupted) {
        g_autoptr(HtmxSpan) cut = clawt_web_badge(
            clawt_message_interrupted_label(), "warn");

        htmx_element_set_attribute(HTMX_ELEMENT(cut), "title",
                                   clawt_message_interrupted_tooltip());
        clawt_web_add(who, g_steal_pointer(&cut));
    }

    /*
     * Handed to the turn that was already running: a quiet badge, so it
     * does not read as a message still waiting for a turn of its own.
     * The room refreshes on the `turn.steered` event like any other.
     */
    if (steered != NULL) {
        g_autoptr(HtmxSpan) mark = clawt_web_badge(
            clawt_message_steered_label(), "");

        htmx_element_set_attribute(HTMX_ELEMENT(mark), "title",
                                   clawt_message_steered_tooltip(steered));
        clawt_web_add(who, g_steal_pointer(&mark));
    }

    /*
     * The daemon's summary of a conversation this agent had with another
     * agent or a bot: libclawt's badge, and the body boxed like the other
     * statements the daemon makes about a conversation.
     */
    if (crosstalk != NULL) {
        /*
         * A handed-back answer (`answer_from`, since 0.34.2) says whose
         * it is; anything else carrying a Flow room is a summary.
         */
        g_autofree gchar *answer = (answer_from != NULL && *answer_from != '\0')
            ? clawt_message_answer_label(answer_from) : NULL;
        g_autoptr(HtmxSpan) mark = clawt_web_badge(
            answer != NULL ? answer : clawt_crosstalk_mark_label(), "info");

        if (answer == NULL)
            htmx_element_set_attribute(HTMX_ELEMENT(mark), "title",
                                       clawt_crosstalk_mark_tooltip());
        clawt_web_add(who, g_steal_pointer(&mark));
        htmx_element_add_class(row, "msg-crosstalk");
    }

    /* What a turn that asked a teammate ended with: drawn quietly. */
    if (waiting_on != NULL && *waiting_on != '\0')
        htmx_element_add_class(row, "msg-interim");

    if (run_start || task != NULL || depth > 1 || acknowledged ||
        consult != NULL || interrupted || steered != NULL ||
        crosstalk != NULL)
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(who));

    htmx_element_add_class(HTMX_ELEMENT(text), "msg-body");
    if (interrupted)
        htmx_element_add_class(HTMX_ELEMENT(text), "msg-interrupted");

    /*
     * Files an agent sent arrive as a `clawt:<id>` block at the end of
     * the body.  The prose goes in the bubble; the files go beneath it,
     * as pictures where they are pictures and as links otherwise -- and
     * the block itself is taken out of the text, because a reader has no
     * use for a list of ids.
     */
    {
        g_autofree gchar *prose = NULL;
        g_autoptr(GPtrArray) files = attachment_ids(body, &prose);

        g_autofree gchar *preface = NULL;
        g_auto(GStrv) labels = NULL;
        g_auto(GStrv) texts = NULL;
        guint sections = 0;

        /*
         * A merged delivery's note is drawn as its sections, one block
         * per result -- split by clawt_merge_split(), the one reader of
         * the format the router writes, so the GTK and libregnum
         * clients cannot split it differently.
         */
        if (merged > 0)
            sections = clawt_merge_split(body, &preface, &labels, &texts);

        if (sections > 0) {
            g_autoptr(HtmxDiv) list = htmx_div_new();
            guint n;

            set_body(HTMX_NODE(text), preface != NULL ? preface : "");
            htmx_element_add_class(HTMX_ELEMENT(list), "merge-sections");

            for (n = 0; n < sections; n++) {
                g_autoptr(HtmxDiv) section = htmx_div_new();
                g_autoptr(HtmxDiv) heading = htmx_div_new();
                g_autoptr(HtmxDiv) part = htmx_div_new();

                htmx_element_add_class(HTMX_ELEMENT(section), "merge-section");
                htmx_element_add_class(HTMX_ELEMENT(heading),
                                       "merge-section-label");
                htmx_node_set_text_content(HTMX_NODE(heading), labels[n]);
                set_body(HTMX_NODE(part), texts[n] != NULL ? texts[n] : "");
                htmx_node_add_child(HTMX_NODE(section), HTMX_NODE(heading));
                htmx_node_add_child(HTMX_NODE(section), HTMX_NODE(part));
                htmx_node_add_child(HTMX_NODE(list), HTMX_NODE(section));
            }

            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(text));
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(list));
        } else if (clawt_chat_should_fold(sender, fold_viewer, body)) {
            /*
             * Another agent's long request to this one: one line until
             * opened, the same rule the GTK and libregnum transcripts
             * ask.  The folded element takes the body element over.
             */
            set_body(HTMX_NODE(text), prose != NULL ? prose : body);
            clawt_web_add(row, clawt_web_fold_element(
                HTMX_ELEMENT(g_steal_pointer(&text)), fold_viewer, sender,
                clawt_web_member(message, "id", NULL), body));
        } else {
            set_body(HTMX_NODE(text), prose != NULL ? prose : body);
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(text));
        }

        if (files != NULL) {
            g_autoptr(HtmxDiv) tray = htmx_div_new();
            guint n;

            htmx_element_add_class(HTMX_ELEMENT(tray), "attachments");

            for (n = 0; n < files->len; n++)
                clawt_web_add(tray,
                              attachment_element(g_ptr_array_index(files, n)));

            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(tray));
        }
    }

    /*
     * One "View in Flow" link per exchange the summary is about, each to
     * that conversation's card on the agent's Flow page
     * (clawt_crosstalk_anchor()), numbered as its section is.
     */
    if (crosstalk != NULL && agent_id != NULL) {
        g_auto(GStrv) targets = clawt_crosstalk_split_targets(crosstalk);
        g_autofree gchar *flow = clawt_web_agent_url(agent_id,
                                                     CLAWT_PAGE_FLOW);
        g_autoptr(HtmxDiv) actions = htmx_div_new();
        guint n = g_strv_length(targets);
        guint t;

        htmx_element_add_class(HTMX_ELEMENT(actions), "crosstalk-actions");

        for (t = 0; t < n; t++) {
            g_autofree gchar *anchor = clawt_crosstalk_anchor(targets[t]);
            g_autofree gchar *href = g_strdup_printf("%s#%s", flow, anchor);
            g_autofree gchar *label = clawt_crosstalk_flow_label(t, n);
            g_autoptr(HtmxA) link = htmx_a_new_with_href(href);

            htmx_element_set_attribute(HTMX_ELEMENT(link), "title",
                                       targets[t]);
            htmx_node_set_text_content(HTMX_NODE(link), label);
            htmx_node_add_child(HTMX_NODE(actions), HTMX_NODE(link));
        }

        if (n > 0)
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(actions));
    }

    /*
     * A mention that was kept and not delivered, and why -- the whole
     * answer to "why did that member never reply", worded by libclawt.
     * Text content, never markup: the reason names agents.
     */
    {
        g_autofree gchar *note = clawt_round_skip_note(
            clawt_web_member(message, "skipped", NULL),
            clawt_web_member(message, "skip_reason", NULL));

        if (note != NULL) {
            g_autoptr(HtmxDiv) skip = htmx_div_new();

            htmx_element_add_class(HTMX_ELEMENT(skip), "skip-note");
            htmx_element_set_attribute(HTMX_ELEMENT(skip), "title",
                                       clawt_round_skip_tooltip());
            htmx_node_set_text_content(HTMX_NODE(skip), note);
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(skip));
        }
    }

    /*
     * And what such a turn is waiting for (since 0.34.2), in libclawt's
     * words: the line itself is only "I have asked", and the answer that
     * follows makes it old news.
     */
    if (waiting_on != NULL && *waiting_on != '\0') {
        g_autofree gchar *note = clawt_message_waiting_note(waiting_on);
        g_autoptr(HtmxDiv) waiting = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(waiting), "skip-note");
        htmx_element_add_class(HTMX_ELEMENT(waiting), "waiting-note");
        htmx_element_set_attribute(HTMX_ELEMENT(waiting), "title",
                                   clawt_message_waiting_tooltip());
        htmx_node_set_text_content(HTMX_NODE(waiting), note);
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(waiting));
    }

    /* Its reactions, and the picker to add one (0.83.0). */
    if (react_room != NULL && clawt_web_member(message, "id", NULL) != NULL)
        clawt_web_add(row, clawt_web_reactions(message, react_room));

    /* Fork from here, in a conversation with one agent. */
    if (fork_room != NULL && clawt_web_member(message, "id", NULL) != NULL)
        clawt_web_add(row, fork_form(agent_id, fork_room,
                                     clawt_web_member(message, "id", NULL)));

    return g_steal_pointer(&row);
}

/*
 * The conversations this agent is in, and which one is on screen.
 *
 * An agent has one with its operator and one with each peer it has
 * talked to. Work handed down a chain is answered back up it, so a
 * delegated answer lives in a peer conversation -- and before this there
 * was nowhere to read one: the operator saw an agent go busy and had no
 * way to see what it was saying to whom.
 *
 * Built from room.list, because a direct room is created the first time
 * two agents speak. An agent that has never delegated has one
 * conversation and no switcher at all: a control offering a single
 * choice costs a line of the page and answers a question nobody asked.
 */
static HtmxElement *
conversation_switcher(ClawtWebApp *app, const gchar *agent_id,
                      const gchar *peer)
{
    g_autoptr(JsonNode) reply = clawt_web_app_call(app, "room.list", NULL);
    JsonArray *rooms = clawt_web_member_array(clawt_web_root(reply), "rooms");
    g_autoptr(HtmxDiv) bar = htmx_div_new();
    g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL, FALSE);
    g_autofree gchar *own = g_strdup_printf("/a/%s/chat", escaped);
    guint peers = 0;
    guint i;

    htmx_element_add_class(HTMX_ELEMENT(bar), "tabs");
    htmx_element_add_class(HTMX_ELEMENT(bar), "conversation-switcher");

    {
        g_autoptr(HtmxA) link = htmx_a_new_with_href(own);

        htmx_element_add_class(HTMX_ELEMENT(link), "tab");
        htmx_node_set_text_content(HTMX_NODE(link), "Chat");

        if (peer == NULL)
            htmx_element_set_attribute(HTMX_ELEMENT(link), "aria-current",
                                       "page");

        htmx_node_add_child(HTMX_NODE(bar), HTMX_NODE(link));
    }

    for (i = 0; rooms != NULL && i < json_array_get_length(rooms); i++) {
        JsonObject *room = json_array_get_object_element(rooms, i);
        JsonArray *members = clawt_web_member_array(room, "members");
        g_autofree GStrv ids = NULL;
        const gchar *other;
        guint m;

        if (members == NULL)
            continue;

        ids = g_new0(gchar *, json_array_get_length(members) + 1);

        for (m = 0; m < json_array_get_length(members); m++)
            ids[m] = (gchar *)json_array_get_string_element(members, m);

        other = clawt_chat_conversation_peer((const gchar *const *)ids,
                                             agent_id);

        if (other == NULL || g_strcmp0(other, "user") == 0)
            continue;

        {
            g_autofree gchar *label = g_strdup_printf("with %s", other);
            g_autofree gchar *quoted = g_uri_escape_string(other, NULL, FALSE);
            g_autofree gchar *href = g_strdup_printf("/a/%s/chat?with=%s",
                                                     escaped, quoted);

            g_autoptr(HtmxA) link = htmx_a_new_with_href(href);

            htmx_element_add_class(HTMX_ELEMENT(link), "tab");
            htmx_node_set_text_content(HTMX_NODE(link), label);

            if (g_strcmp0(peer, other) == 0)
                htmx_element_set_attribute(HTMX_ELEMENT(link),
                                           "aria-current", "page");

            htmx_node_add_child(HTMX_NODE(bar), HTMX_NODE(link));
            peers++;
        }
    }

    if (peers == 0)
        return NULL;

    return HTMX_ELEMENT(g_steal_pointer(&bar));
}

/*
 * Fetch a room's steps, oldest first.
 *
 * @live narrows it to the running turn -- the steps taken since the
 * room's last message.  The daemon decides where that boundary is,
 * because this client draws steps in two places and the two must agree
 * or the turn that just finished appears twice.
 *
 * Returns: (transfer full) (element-type ClawtTurnStep)
 */
static GPtrArray *
fetch_steps(ClawtWebApp *app, const gchar *agent_id, const gchar *peer,
            gboolean live, const gchar *session_room)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    GPtrArray *steps;
    JsonArray *array;
    guint i;

    steps = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_turn_step_free);

    if (session_room != NULL && session_room[0] != '\0') {
        clawt_web_payload_set(payload, "room", session_room);
        clawt_web_payload_set(payload, "as", "user");
    } else {
        clawt_web_payload_set(payload, "room", peer != NULL ? peer : agent_id);
        clawt_web_payload_set(payload, "as", peer != NULL ? agent_id : "user");
    }

    if (live)
        clawt_web_payload_set(payload, "live", "true");

    reply = clawt_web_app_call(app, "room.steps",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    array = clawt_web_member_array(clawt_web_root(reply), "steps");

    for (i = 0; array != NULL && i < json_array_get_length(array); i++) {
        JsonObject *entry = json_array_get_object_element(array, i);
        ClawtTurnStep *step;

        if (entry == NULL)
            continue;

        step = clawt_turn_step_new_from_object(
            entry, clawt_web_member(entry, "agent", NULL));

        if (step != NULL)
            g_ptr_array_add(steps, step);
    }

    return steps;
}

/*
 * One collapsed run of tool calls, expandable to the commands in it.
 *
 * A <details> rather than a tooltip: the commands are what you want
 * when the answer looks wrong, and a tooltip cannot be selected,
 * copied, or kept on screen while you read the reply beside it.  It is
 * also the one disclosure widget that needs no script, which matters
 * for a page that must fetch nothing at load.
 */
static HtmxElement *
step_run_element(GPtrArray *steps, guint from, guint to, guint failed)
{
    g_autoptr(HtmxDetails) details = htmx_details_new();
    g_autoptr(HtmxSummary) summary = NULL;
    g_autofree gchar *label = clawt_turn_step_run_summary(steps, from, to);
    g_autofree gchar *css = NULL;
    guint i;

    css = g_strdup_printf("turn-step turn-run %s", failed > 0 ? "bad" : "good");
    htmx_element_add_class(HTMX_ELEMENT(details), css);

    summary = htmx_summary_new_with_text(label);
    htmx_node_add_child(HTMX_NODE(details), HTMX_NODE(summary));

    for (i = from; i < to; i++) {
        ClawtTurnStep *step = g_ptr_array_index(steps, i);
        g_autofree gchar *line = NULL;
        g_autofree gchar *row_css = NULL;

        /* Calls only -- see the GTK client's twin of this loop. */
        if (!clawt_turn_step_is_call(step))
            continue;

        line = clawt_turn_step_summary(step);
        row_css = g_strdup_printf("turn-run-cmd %s",
                                  clawt_turn_step_tone(step));
        clawt_web_add(details, clawt_web_text(line, row_css));
    }

    return HTMX_ELEMENT(g_steal_pointer(&details));
}

/*
 * Draws @steps into @parent: runs collapsed, prose as it was written.
 *
 * Shared by the interleaved history and the live tail, because they are
 * the same content drawn at different times -- and the collapsing rule
 * itself comes from libclawt, so this client and the GTK one cannot
 * disagree about where a run begins or what it is called.
 */
static void
fill_steps(gpointer parent, GPtrArray *steps, guint from, guint end)
{
    guint i;

    for (i = from; i < end; ) {
        ClawtTurnStep *step = g_ptr_array_index(steps, i);

        if (clawt_turn_step_joins_run(step)) {
            guint run_start = i;
            guint failed = 0;

            i = clawt_turn_step_run_extent(steps, i, end, NULL, &failed);

            clawt_web_add(parent,
                          step_run_element(steps, run_start, i, failed));
            continue;
        }

        /* Prose, a status, a trimmed-result notice or an app's card. */
        clawt_web_add(parent, clawt_web_step_element(step));
        i++;
    }
}

/*
 * A block of steps, for dropping between two messages.
 */
static HtmxElement *
steps_block(GPtrArray *steps, guint from, guint end)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();

    htmx_element_add_class(HTMX_ELEMENT(box), "turn-steps");
    fill_steps(box, steps, from, end);

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

/*
 * What the turn running in this conversation is doing right now.
 *
 * Its own region rather than part of the transcript, and listening for
 * `step` rather than `fleet`: a turn produces tens of steps, and
 * re-fetching a whole conversation for each one would make every open
 * browser pay for the agent working.  Undotted because a dot in an
 * hx-trigger is a class selector.
 *
 * Only the *running* turn, from the daemon's own definition of that
 * boundary.  Everything older is drawn interleaved through the
 * transcript where it happened, and a region that showed those too
 * would draw the turn that just finished a second time.
 */
static HtmxElement *
turn_steps(ClawtWebApp *app, const gchar *agent_id, const gchar *peer,
           const gchar *session_room)
{
    g_autoptr(HtmxDiv) box = htmx_div_new();
    g_autoptr(GPtrArray) steps = fetch_steps(app, agent_id, peer, TRUE,
                                             session_room);

    htmx_element_add_class(HTMX_ELEMENT(box), "turn-steps");
    htmx_element_set_id(HTMX_ELEMENT(box), "turn-steps");

    {
        g_autofree gchar *url = NULL;
        g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL, FALSE);

        if (session_room != NULL && session_room[0] != '\0') {
            g_autofree gchar *quoted = g_uri_escape_string(session_room,
                                                           NULL, FALSE);

            url = g_strdup_printf("/f/a/%s/steps?session=%s", escaped, quoted);
        } else if (peer != NULL) {
            g_autofree gchar *with = g_uri_escape_string(peer, NULL, FALSE);

            /* or the first refresh shows the operator's conversation */
            url = g_strdup_printf("/f/a/%s/steps?with=%s", escaped, with);
        } else {
            url = g_strdup_printf("/f/a/%s/steps", escaped);
        }
        htmx_element_set_attribute(HTMX_ELEMENT(box), "hx-get", url);
        htmx_element_set_attribute(HTMX_ELEMENT(box), "hx-trigger",
                                   "sse:step");
        htmx_element_set_attribute(HTMX_ELEMENT(box), "hx-swap", "outerHTML");
    }

    fill_steps(box, steps, 0, steps->len);

    /*
     * And a turn that has shown nothing at all yet, offered to rescue
     * (web-rescue.c).  Only in the operator's own conversation: the
     * buttons stop the agent, which is the operator's to do.
     */
    if (peer == NULL)
        clawt_web_add_rescue_card(app, HTMX_ELEMENT(box), agent_id);

    return HTMX_ELEMENT(g_steal_pointer(&box));
}

/*
 * Draws the room's decisions from @from that were asked before
 * @message_ts (seconds), and says where it stopped.  The comparison is
 * clawt_decision_precedes(), shared with the other two clients, so the
 * three cannot place one question in three different spots.
 */
static guint
inline_decisions_before(HtmxDiv *into, JsonArray *asked, guint from,
                        gint64 message_ts)
{
    guint at = from;

    while (asked != NULL && at < json_array_get_length(asked)) {
        JsonObject *object = json_array_get_object_element(asked, at);
        g_autoptr(ClawtDecision) decision =
            clawt_decision_new_from_object(object);

        if (decision != NULL &&
            !clawt_decision_precedes(decision, message_ts))
            break;

        if (decision != NULL)
            clawt_web_add(into, clawt_web_decision_inline(object, NULL));

        at++;
    }

    return at;
}

/*
 * The "New messages" rule, as the page script draws it live -- the same
 * class and id, so the script finds a server-drawn rule and leaves it
 * alone instead of drawing a second one.
 */
static HtmxElement *
unread_rule(void)
{
    g_autoptr(HtmxDiv) rule = htmx_div_new();

    htmx_element_add_class(HTMX_ELEMENT(rule), "unread-rule");
    htmx_element_set_id(HTMX_ELEMENT(rule), "unread-rule");
    htmx_node_set_text_content(HTMX_NODE(rule), "New messages");

    return HTMX_ELEMENT(g_steal_pointer(&rule));
}

static HtmxElement *
transcript(ClawtWebApp *app, const gchar *agent_id, gboolean is_room,
           gboolean cleared, const gchar *peer, const gchar *session_room)
{
    g_autoptr(HtmxDiv) scroll = htmx_div_new();
    g_autoptr(HtmxDiv) inner = htmx_div_new();
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *messages;
    gint rule_at = -1;
    guint i;

    htmx_element_add_class(HTMX_ELEMENT(scroll), "transcript");
    htmx_element_set_id(HTMX_ELEMENT(scroll), "transcript");

    /*
     * Re-fetched on any fleet event rather than polled. A reply can take
     * minutes, and a poll short enough to feel live is a request every
     * second or two for the whole time nothing is happening.
     */
    {
        g_autofree gchar *url = NULL;
        g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL, FALSE);

        /*
         * With the peer, or the refresh would swap the operator's own
         * chat in over the peer conversation on the first fleet event.
         */
        if (session_room != NULL && session_room[0] != '\0') {
            g_autofree gchar *quoted = g_uri_escape_string(session_room,
                                                           NULL, FALSE);

            url = g_strdup_printf("/f/a/%s/transcript?session=%s", escaped,
                                  quoted);
        } else if (peer != NULL) {
            g_autofree gchar *with = g_uri_escape_string(peer, NULL, FALSE);

            url = g_strdup_printf("/f/a/%s/transcript?with=%s", escaped,
                                  with);
        } else {
            /*
             * A room asks as a room: the fragment records what is being
             * read, and an id alone does not say which of the two it is.
             */
            url = g_strdup_printf("/f/%s/%s/transcript", is_room ? "r" : "a",
                                  escaped);
        }
        htmx_element_set_attribute(HTMX_ELEMENT(scroll), "hx-get", url);
        /*
         * The umbrella event, not the individual ones. The daemon's kinds
         * are dotted -- `mailbox.queued`, `agent.changed` -- and a dot in
         * an hx-trigger is a class selector, so naming them here works
         * for exactly the undotted ones. Listening for "fleet" also means
         * a kind the daemon grows later arrives without an edit; naming
         * them one by one is how a client quietly stops updating for
         * whichever was added last.
         */
        htmx_element_set_attribute(HTMX_ELEMENT(scroll), "hx-trigger",
                                   "sse:fleet");
        htmx_element_set_attribute(HTMX_ELEMENT(scroll), "hx-swap",
                                   "outerHTML");
    }

    htmx_element_add_class(HTMX_ELEMENT(inner), "transcript-inner");

    /*
     * /clear hides the transcript here and nowhere else. The history is
     * the daemon's, and a command that tidied the view must not be one
     * that destroyed it -- /reset is the one that clears a session, and
     * it says so. The next refresh brings it back, which is the point.
     */
    if (cleared) {
        clawt_web_add(inner, clawt_web_empty(
            "Cleared on screen",
            "Nothing was deleted. Reload, or send anything, to see the "
            "conversation again. /reset is the one that clears the "
            "agent's session."));

        htmx_node_add_child(HTMX_NODE(scroll), HTMX_NODE(inner));

        return HTMX_ELEMENT(g_steal_pointer(&scroll));
    }

    /*
     * The operator's own conversation, or one between this agent and a
     * peer. The daemon resolves either from a member and a viewer, so
     * neither client has to know how a direct room is named.
     */
    if (session_room != NULL && session_room[0] != '\0') {
        clawt_web_payload_set(payload, "room", session_room);
        clawt_web_payload_set(payload, "as", "user");
    } else {
        clawt_web_payload_set(payload, "room",
                              peer != NULL ? peer : agent_id);
        clawt_web_payload_set(payload, "as",
                              peer != NULL ? agent_id : "user");
    }
    clawt_web_payload_set_int(payload, "limit", 200);

    reply = clawt_web_app_call(app, "room.history",
                               clawt_web_payload_take(g_steal_pointer(&payload)));
    messages = clawt_web_member_array(clawt_web_root(reply), "messages");

    /*
     * Where "New messages" goes: above the first message somebody else
     * sent after the operator's read mark, which the daemon holds
     * (`read_upto`) -- the rule every client shares.  Not in a peer
     * conversation, which the operator is not part of.  The page script
     * keeps it in place across the fragment refreshes that follow,
     * since by then the mark has moved on.
     */
    if (peer == NULL)
        rule_at = clawt_unread_rule_index(
            messages, clawt_web_member(clawt_web_root(reply), "read_upto",
                                       NULL));

    if (messages == NULL || json_array_get_length(messages) == 0) {
        clawt_web_add(inner,
                      clawt_web_empty("Nothing said yet",
                                      "Send something below. A stopped agent "
                                      "still receives it -- the message waits "
                                      "in its mailbox until it starts."));
    }

    {
        g_autofree gchar *run_sender = NULL;
        g_autofree gchar *run_day = NULL;
        gint64 run_round = 0;
        g_autoptr(JsonNode) agent_reply = clawt_web_find_agent(app, agent_id);
        /*
         * The room a message here forks from: a session, or the
         * operator's main room with this agent -- never a room page
         * (agent_id is then the room's) or two agents' conversation.
         */
        g_autofree gchar *fork_room =
            (peer != NULL || clawt_web_root(agent_reply) == NULL)
                ? NULL
                : (session_room != NULL && session_room[0] != '\0')
                    ? g_strdup(session_room)
                    : clawt_room_manager_direct_id("user", agent_id);
        g_autofree gchar *color = g_strdup(clawt_web_member(
            clawt_web_member_object(clawt_web_root(agent_reply), "settings"),
            "color", NULL));
        gboolean has_avatar = clawt_web_member_bool(
            clawt_web_member_object(clawt_web_root(agent_reply), "agent"),
            "has_avatar", FALSE);

        /*
         * Messages and steps, merged on time.
         *
         * They are fetched separately -- one is the room's transcript,
         * the other is what the agent did producing it -- and appending
         * the steps afterwards would pile every tool call a room has
         * made at the bottom, under answers they came *before*.  The
         * merge puts each stretch back between the message that
         * prompted it and the answer it produced.
         *
         * The comparison is clawt_turn_step_precedes_message(), from
         * libclawt, with the message's id breaking a same-second tie,
         * because the two stamps are in different units and because the
         * GTK client merges the same two lists.
         */
        g_autoptr(GPtrArray) steps = fetch_steps(app, agent_id, peer, FALSE,
                                                 session_room);
        g_autoptr(JsonNode) asked_reply = NULL;
        JsonArray *asked = NULL;
        guint s_at = 0;
        guint d_at = 0;

        /*
         * And the decisions asked from this room, merged on time the
         * same way: each drawn where it was asked, as buttons while it
         * is open and as how it ended once it is not.  The room is the
         * one room.history resolved, so this client never spells a
         * direct room's name itself.
         */
        {
            const gchar *room = clawt_web_member(clawt_web_root(reply),
                                                 "room", NULL);

            if (room != NULL) {
                ClawtWebPayload *query = clawt_web_payload_new();

                clawt_web_payload_set(query, "room", room);
                asked_reply = clawt_web_app_call(app, "decision.list",
                                                 clawt_web_payload_take(query));
                asked = clawt_web_member_array(clawt_web_root(asked_reply),
                                               "decisions");
            }
        }

        for (i = 0; messages != NULL && i < json_array_get_length(messages);
             i++) {
            JsonObject *one = json_array_get_object_element(messages, i);
            gint64 ts = clawt_web_member_int(one, "ts", 0);
            guint run = s_at;

            d_at = inline_decisions_before(inner, asked, d_at, ts);
            g_autoptr(GDateTime) when = (ts > 0)
                ? g_date_time_new_from_unix_local(ts)
                : g_date_time_new_now_local();
            g_autofree gchar *day = g_date_time_format(when, "%Y-%m-%d");
            const gchar *sender = clawt_web_member(one, "sender", "?");
            gboolean new_day;
            gboolean run_start;

            /*
             * The rule comes from libclawt, so this client and the GTK
             * one cannot disagree about where a run begins.
             */
            run_start = clawt_chat_run_is_start(run_sender, run_day, sender,
                                                day, &new_day);

            while (run < steps->len &&
                   clawt_turn_step_precedes_message(
                       g_ptr_array_index(steps, run), ts,
                       clawt_web_member(one, "id", NULL)))
                run++;

            if (run > s_at) {
                clawt_web_add(inner, steps_block(steps, s_at, run));
                s_at = run;
            }

            if (new_day)
                clawt_web_add(inner, day_divider(ts));

            /*
             * A group room's round, marked where it changes.  A new round
             * names its first speaker again, as a new day does.
             */
            {
                gint64 round = clawt_web_member_int(one, "round", 0);

                if (round > 0 && round != run_round) {
                    clawt_web_add(inner, round_divider(round));
                    run_round = round;
                    run_start = TRUE;
                }
            }

            g_free(run_sender);
            run_sender = g_strdup(sender);
            g_free(run_day);
            run_day = g_steal_pointer(&day);

            if ((gint)i == rule_at)
                clawt_web_add(inner, unread_rule());

            /*
             * A change note is one compact row; the message after it
             * starts a run of its own, naming its sender again.
             */
            if (clawt_web_member(one, "change", NULL) != NULL) {
                clawt_web_add(inner, change_note_element(one));
                g_clear_pointer(&run_sender, g_free);
                continue;
            }

            clawt_web_add(inner,
                          message_element(one, agent_id, has_avatar,
                                          run_start, color,
                                          /*
                                           * Only a peer conversation
                                           * folds: a room page is drawn
                                           * through here too, with the
                                           * room's id in agent_id.
                                           */
                                          peer != NULL ? agent_id
                                                       : NULL,
                                          fork_room,
                                          clawt_web_member(clawt_web_root(reply),
                                                           "room", NULL)));
            /* A message's tick in a conversation with another fleet (0.73.0). */
            {
                const gchar *tick = clawt_fed_delivery_label(
                    clawt_web_member(one, "delivery", NULL));

                if (tick != NULL) {
                    g_autoptr(HtmxDiv) mark = htmx_div_new();

                    htmx_element_add_class(HTMX_ELEMENT(mark), "fed-delivery");
                    if (clawt_web_member(one, "delivery_detail", NULL) != NULL)
                        htmx_element_set_attribute(HTMX_ELEMENT(mark), "title",
                            clawt_web_member(one, "delivery_detail", ""));
                    htmx_node_set_text_content(HTMX_NODE(mark), tick);
                    htmx_node_add_child(HTMX_NODE(inner), HTMX_NODE(mark));
                }
            }
        }

        /*
         * And anything after the last message that is not the running
         * turn -- the live region below draws that, from the daemon's
         * own boundary, so the two cannot overlap.
         */
        if (s_at < steps->len)
            clawt_web_add(inner, steps_block(steps, s_at, steps->len));

        inline_decisions_before(inner, asked, d_at, G_MAXINT64);
    }

    /*
     * On screen is read: the conversation's mark moves to the last
     * message drawn, which clears its count in every client.  Only when
     * it is not there already -- the `room.read` event that answers is
     * itself a fleet event, which re-renders this fragment, and
     * re-marking unconditionally would go round that loop for ever.
     */
    if (peer == NULL && messages != NULL &&
        json_array_get_length(messages) > 0 &&
        json_object_has_member(clawt_web_root(reply), "read_upto")) {
        const gchar *last = clawt_web_member(
            json_array_get_object_element(messages,
                                          json_array_get_length(messages) - 1),
            "id", NULL);
        const gchar *room = clawt_web_member(clawt_web_root(reply), "room",
                                             NULL);

        if (last != NULL && room != NULL &&
            g_strcmp0(last, clawt_web_member(clawt_web_root(reply),
                                             "read_upto", NULL)) != 0) {
            ClawtWebPayload *mark = clawt_web_payload_new();
            g_autoptr(JsonNode) marked = NULL;

            clawt_web_payload_set(mark, "room", room);
            clawt_web_payload_set(mark, "upto", last);
            marked = clawt_web_app_call(app, "room.read",
                                        clawt_web_payload_take(mark));
        }
    }

    /*
     * What the agent is doing right now, at the live end -- after the
     * messages and before the anchor, so it reads as the continuation
     * of the conversation rather than as a panel beside it.
     */
    {
        g_autoptr(HtmxElement) live = turn_steps(app, agent_id, peer,
                                                 session_room);

        htmx_node_add_child(HTMX_NODE(inner), HTMX_NODE(live));
    }

    /*
     * An anchor at the end plus a scroll on load, because a transcript
     * that opens at the top shows the oldest message -- which for a long
     * conversation is the one line nobody wants.
     */
    {
        g_autoptr(HtmxDiv) anchor = htmx_div_new();

        htmx_element_set_id(HTMX_ELEMENT(anchor), "transcript-end");
        htmx_node_add_child(HTMX_NODE(inner), HTMX_NODE(anchor));
    }

    htmx_node_add_child(HTMX_NODE(scroll), HTMX_NODE(inner));

    return HTMX_ELEMENT(g_steal_pointer(&scroll));
}

/* ── The composer ────────────────────────────────────────────────── */

/*
 * Stop, inside the composer row so it sits beside Send.
 *
 * Explicitly type="button" and posting on its own. A <button> with no
 * type inside a <form> is a submit button, so the obvious spelling would
 * have sent the half-typed message instead of stopping the turn -- and a
 * nested <form> is not an option either: the browser drops the inner
 * tags silently and the click posts the message just the same.
 *
 * Before Send in the row, so Send never moves as this appears and
 * disappears. A button that shifts under the cursor mid-click is how
 * somebody stops an agent they meant to talk to.
 */
static HtmxElement *
stop_turn_button(const gchar *agent_id)
{
    g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL, FALSE);
    g_autofree gchar *action = g_strdup_printf("/a/%s/interrupt", escaped);
    g_autoptr(HtmxButton) stop = clawt_web_post_button("Stop", action,
                                                       "danger", NULL);

    htmx_element_set_attribute(HTMX_ELEMENT(stop), "type", "button");
    htmx_element_add_class(HTMX_ELEMENT(stop), "stop-turn");
    htmx_element_set_attribute(HTMX_ELEMENT(stop), "title",
                               "Stop what this agent is doing now. Kills the "
                               "CLI running the turn and everything it "
                               "started; the agent stays up.");

    return HTMX_ELEMENT(g_steal_pointer(&stop));
}

/*
 * Where a half-typed message is kept for this page.
 *
 * Through clawt_draft_key() and #ClawtDraftStore, which is the same
 * pair the GTK composer uses -- one file, one spelling of the key, so
 * the two clients cannot disagree about where a draft lives.
 */
static gchar *
draft_key_for(ClawtWebApp *app, const gchar *agent_id)
{
    return clawt_draft_key(clawt_web_app_get_connection_name(app), agent_id);
}

static gboolean
members_include(JsonArray *members, const gchar *name)
{
    guint i;

    for (i = 0; members != NULL && i < json_array_get_length(members); i++) {
        if (g_strcmp0(json_array_get_string_element(members, i), name) == 0)
            return TRUE;
    }

    return FALSE;
}

/* ── Slash commands ──────────────────────────────────────────────── */

/*
 * The same twenty-one the GTK composer answers, with the same names.
 *
 * They are handled here rather than sent to the agent for the reason they
 * are there: /reset and /stop are things to do *to* an agent, and a chat
 * that forwarded them would be asking the agent to reset itself, which it
 * cannot do.
 *
 * Three of them mean something slightly different in a browser, and the
 * table says so rather than leaving somebody to find out: /compose opens
 * a full-page box instead of $EDITOR, /copy shows the text to select
 * instead of reaching a clipboard on a machine that may not be yours, and
 * /edit opens the file in the page for the same reason.
 */
static const struct {
    const gchar *name;
    const gchar *argument;
    const gchar *summary;
} commands[] = {
    { "/help",    NULL,      "list these commands" },
    { "/start",   NULL,      "start this agent" },
    { "/stop",    NULL,      "stop this agent" },
    { "/restart", NULL,      "restart this agent" },
    { "/interrupt", NULL,    "stop what it is doing now, without stopping it" },
    { "/attach",  NULL,      "send a file with the next message" },
    { "/compose", NULL,      "write the message in a full-page box" },
    { "/edit",    "[file]",  "open a workspace file to edit here" },
    { "/files",   NULL,      "list this agent's workspace files" },
    { "/memory",  "<query>", "search what this agent has remembered" },
    { "/recall",  "<query>", "search what was said, in every room and "
                             "every session" },
    { "/agents",  NULL,      "who is in the fleet" },
    { "/flow",    NULL,      "go to the conversations between agents" },
    { "/tasks",   NULL,      "go to the task board" },
    { "/reset",   NULL,      "clear this conversation: one named session, or the agent's whole AI session" },
    { "/retry",   NULL,      "send your last message again" },
    { "/session", "new|<name>", "open, rename or archive a named session" },
    { "/export",  "[org]",   "download the conversation: text, markdown or org" },
    { "/copy",    "[org]",   "show the conversation to copy: text, markdown or org" },
    { "/clear",   NULL,      "clear this transcript on screen only" },
    { "/new",     NULL,      "create an agent" }
};

static HtmxElement *
composer_for(ClawtWebApp *app, const gchar *base, const gchar *target,
             gboolean busy, gboolean attachments, JsonArray *members,
             const gchar *session_room)
{
    g_autoptr(HtmxElement) foot = HTMX_ELEMENT(htmx_footer_new());
    g_autoptr(HtmxDiv) inner = htmx_div_new();
    g_autofree gchar *escaped = g_uri_escape_string(target, NULL, FALSE);
    g_autofree gchar *action = NULL;
    g_autofree gchar *draft_action = NULL;
    const gchar *agent_id = target;
    gboolean named = session_room != NULL && session_room[0] != '\0';
    g_autofree gchar *key = draft_key_for(app, named ? session_room
                                                     : agent_id);
    g_autofree gchar *draft = clawt_draft_store_get(NULL, key);
    g_autoptr(HtmxForm) form = NULL;
    g_autoptr(HtmxDiv) pop = htmx_div_new();
    g_autoptr(HtmxDiv) pop_inner = htmx_div_new();
    g_autoptr(HtmxTextarea) area = htmx_textarea_new_with_name("body");

    /*
     * The named session rides on the action URL. The agent composer
     * posts multipart, and a hidden field in that body is not a form
     * value -- the query string is, for a send and for a slash command.
     */
    if (named) {
        g_autofree gchar *quoted = g_uri_escape_string(session_room, NULL,
                                                       FALSE);

        action = g_strdup_printf("/%s/%s/send?session=%s", base, escaped,
                                 quoted);
        draft_action = g_strdup_printf("/%s/%s/draft?session=%s", base,
                                       escaped, quoted);
    } else {
        action = g_strdup_printf("/%s/%s/send", base, escaped);
        draft_action = g_strdup_printf("/%s/%s/draft", base, escaped);
    }

    form = clawt_web_form(action);

    htmx_element_add_class(foot, "composer");
    htmx_element_add_class(HTMX_ELEMENT(inner), "composer-inner");

    /*
     * The completion lists live here rather than inside the entry's
     * row: they are taller than the composer and sit above it, and the
     * composer is the box that reserves the transcript's scrollbar
     * gutter -- which makes it a scroll container, which clips.
     */
    htmx_element_add_class(HTMX_ELEMENT(pop), "composer-pop");
    htmx_element_add_class(HTMX_ELEMENT(pop_inner), "composer-pop-inner");

    htmx_element_set_attribute(HTMX_ELEMENT(area), "rows", "1");
    htmx_element_set_attribute(HTMX_ELEMENT(area), "placeholder",
                               "Message, or /help for commands");
    htmx_element_set_attribute(HTMX_ELEMENT(area), "autofocus", "autofocus");
    htmx_element_set_id(HTMX_ELEMENT(area), "composer-body");

    /*
     * What was left here last time, and a post that keeps it up to date.
     *
     * Debounced by a second rather than saved per keystroke: this writes
     * a file, and a page open while somebody types a paragraph would
     * otherwise rewrite it two hundred times.  hx-swap="none" because
     * the answer is 204 and replacing the composer under the cursor is
     * how you lose the rest of the sentence.
     */
    if (draft != NULL)
        htmx_node_set_text_content(HTMX_NODE(area), draft);

    htmx_element_set_attribute(HTMX_ELEMENT(area), "hx-post", draft_action);
    htmx_element_set_attribute(HTMX_ELEMENT(area), "hx-trigger",
                               "keyup changed delay:1s");
    htmx_element_set_attribute(HTMX_ELEMENT(area), "hx-swap", "none");

    /*
     * Only the text, and as an ordinary form post.  htmx sends the
     * enclosing form's fields with this request and inherits its
     * hx-encoding: once the form carries files, every debounced draft
     * save would upload whatever was chosen as well -- and arrive as
     * multipart, which the draft route does not read, so the draft
     * would be wiped by the save meant to keep it.
     */
    if (attachments) {
        htmx_element_set_attribute(HTMX_ELEMENT(area), "hx-params", "body");
        htmx_element_set_attribute(HTMX_ELEMENT(area), "hx-encoding",
                                   "application/x-www-form-urlencoded");
    }

    htmx_node_add_child(HTMX_NODE(inner), HTMX_NODE(area));

    /*
     * The `/` completions, empty until somebody types one.
     *
     * Not fetched at page load: this client must work on a tailnet with
     * nothing to fetch from, and the list is per-agent and changes while
     * the page is open -- a list rendered at load would be stale exactly
     * when it mattered. htmx asks on the first `/`, once.
     */
    {
        g_autoptr(HtmxDiv) popover = htmx_div_new();
        gsize c;

        htmx_element_add_class(HTMX_ELEMENT(popover), "slash-popover");
        htmx_element_set_id(HTMX_ELEMENT(popover), "slash-popover");

        /*
         * The built-in commands, rendered rather than fetched.
         *
         * They are in the table above and reached this list from
         * nowhere: it was filled entirely from `skill.commands`, so what
         * somebody saw after typing `/` was their skills and not one of
         * the twenty-one commands the composer actually answers -- no
         * `/help`, no `/stop`, no `/export` -- while the GTK list has
         * shown both all along.
         *
         * Rendered, so it costs no request; which is also what makes it
         * work in a room, where there is no agent to ask.
         */
        for (c = 0; c < G_N_ELEMENTS(commands); c++) {
            g_autoptr(HtmxButton) item = NULL;
            g_autoptr(HtmxSpan) label = htmx_span_new();
            g_autoptr(HtmxSpan) hint = htmx_span_new();
            g_autofree gchar *shown = commands[c].argument != NULL
                ? g_strdup_printf("%s %s", commands[c].name,
                                  commands[c].argument)
                : g_strdup(commands[c].name);

            item = htmx_button_new();
            htmx_element_add_class(HTMX_ELEMENT(item), "slash-item");
            htmx_element_set_attribute(HTMX_ELEMENT(item), "type", "button");
            htmx_element_set_attribute(HTMX_ELEMENT(item), "data-command",
                                       commands[c].name);

            htmx_element_add_class(HTMX_ELEMENT(label), "slash-name");
            htmx_node_set_text_content(HTMX_NODE(label), shown);
            clawt_web_add(item, g_steal_pointer(&label));

            htmx_element_add_class(HTMX_ELEMENT(hint), "slash-hint");
            htmx_node_set_text_content(HTMX_NODE(hint), commands[c].summary);
            clawt_web_add(item, g_steal_pointer(&hint));

            htmx_node_add_child(HTMX_NODE(popover), HTMX_NODE(item));
        }

        /*
         * And the agent's own skills, appended when somebody first types
         * a slash.  `beforeend`, not `innerHTML`: replacing would throw
         * away every built-in above.
         *
         * Asked for only when there is an agent.  `skill.commands`
         * requires one and answers "no such agent" for anything else --
         * so a room asking with its own id, which is what this did, got
         * an empty list and drew nothing at all.
         */
        if (g_strcmp0(base, "a") == 0) {
            g_autofree gchar *url =
                g_strdup_printf("/a/%s/commands", escaped);

            htmx_element_set_attribute(HTMX_ELEMENT(popover), "hx-get", url);
            htmx_element_set_attribute(HTMX_ELEMENT(popover), "hx-trigger",
                                       "clawtilla:slash");
            htmx_element_set_attribute(HTMX_ELEMENT(popover), "hx-target",
                                       "this");
            htmx_element_set_attribute(HTMX_ELEMENT(popover), "hx-swap",
                                       "beforeend");
        }

        htmx_node_add_child(HTMX_NODE(pop_inner), HTMX_NODE(popover));
    }

    /*
     * The `@` completions, rendered whole rather than fetched.
     *
     * Unlike the slash commands there is nothing to ask for: the roster
     * came back with the page, and a room with twenty members is twenty
     * short list items.  So this costs no request at all, which is what
     * this client wants on a tailnet with no route out.
     *
     * The script only decides what to *offer*.  Whether an `@name`
     * actually reaches somebody is settled by clawt_mention_names() in
     * the daemon, so a name offered here that the matcher would not
     * accept produces a message that reaches nobody -- which is why the
     * list is built from the room's own members and never from
     * anything somebody typed.
     */
    if (members != NULL && json_array_get_length(members) > 0) {
        g_autoptr(HtmxDiv) popover = htmx_div_new();
        guint i;

        htmx_element_add_class(HTMX_ELEMENT(popover), "slash-popover");
        htmx_element_add_class(HTMX_ELEMENT(popover), "mention-popover");
        htmx_element_set_id(HTMX_ELEMENT(popover), "mention-popover");

        for (i = 0; i < json_array_get_length(members); i++) {
            const gchar *member = json_array_get_string_element(members, i);
            g_autoptr(HtmxButton) item = NULL;
            g_autofree gchar *label = NULL;

            if (member == NULL || *member == '\0')
                continue;

            label = g_strconcat("@", member, NULL);
            item = htmx_button_new_with_label(label);
            htmx_element_add_class(HTMX_ELEMENT(item), "slash-item");
            htmx_element_add_class(HTMX_ELEMENT(item), "mention-item");
            htmx_element_set_attribute(HTMX_ELEMENT(item), "type", "button");
            htmx_element_set_attribute(HTMX_ELEMENT(item), "data-mention",
                                       member);
            htmx_node_add_child(HTMX_NODE(popover), HTMX_NODE(item));
        }

        /*
         * `@all` last, because it is the expensive one: it costs every
         * member a model turn.  Offered here and not to an agent, which
         * is the whole of the rule -- this client always posts as the
         * operator.
         *
         * Skipped when a member is literally called `all`, which a
         * hand-edited config can still produce: the broadcast resolver
         * defers to that member, so a second row spelled the same way
         * would insert identical text and mean something else.
         */
        if (!members_include(members, CLAWT_MENTION_ALL)) {
            g_autoptr(HtmxButton) item =
                htmx_button_new_with_label("@" CLAWT_MENTION_ALL);

            htmx_element_add_class(HTMX_ELEMENT(item), "slash-item");
            htmx_element_add_class(HTMX_ELEMENT(item), "mention-item");
            htmx_element_set_attribute(HTMX_ELEMENT(item), "type", "button");
            htmx_element_set_attribute(HTMX_ELEMENT(item), "data-mention",
                                       CLAWT_MENTION_ALL);
            htmx_node_add_child(HTMX_NODE(popover), HTMX_NODE(item));
        }

        htmx_node_add_child(HTMX_NODE(pop_inner), HTMX_NODE(popover));
    }

    /*
     * The `:shortcode` completions (0.83.0): empty here and filled from
     * /f/emoji as somebody types -- the table is thousands of rows, too
     * many to put in every page the way the members are.
     */
    {
        g_autoptr(HtmxDiv) popover = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(popover), "slash-popover");
        htmx_element_add_class(HTMX_ELEMENT(popover), "emoji-popover");
        htmx_element_set_id(HTMX_ELEMENT(popover), "emoji-popover");
        htmx_node_add_child(HTMX_NODE(pop_inner), HTMX_NODE(popover));
    }

    if (busy)
        clawt_web_add(inner, stop_turn_button(agent_id));

    /*
     * Files go with the message, in the same post.
     *
     * The picker used to be a form of its own posting to /attach, which
     * wrote the file into the agent's workspace and stopped: nothing
     * told the agent it was there, so it was a file the agent would
     * never open.  One form means one send -- the files are put, the
     * block naming them is added to the text, and the agent reads both
     * as one message, as it does from the GTK and lrg composers.
     *
     * A <label> around a hidden input, so the control reads as a button
     * beside Send rather than the browser's own "Choose files / No file
     * chosen" pair, which says nothing once the chips below list what
     * was picked.  Paste and drop add to the same input (web-ui.c).
     */
    /*
     * Every file this conversation has carried, as a grid.  Beside the
     * composer rather than above the transcript, which is the page's
     * scroller and whose grid track would have to make room for a row.
     */
    {
        g_autofree gchar *gallery = g_strdup_printf("/%s/%s/attachments",
                                                    base, escaped);
        g_autoptr(HtmxA) files = htmx_a_new_with_href(gallery);

        htmx_element_add_class(HTMX_ELEMENT(files), "btn");
        htmx_element_add_class(HTMX_ELEMENT(files), "files-link");
        htmx_element_set_attribute(HTMX_ELEMENT(files), "title",
                                   "Every file sent in this conversation");
        htmx_node_set_text_content(HTMX_NODE(files), "Files");
        htmx_node_add_child(HTMX_NODE(inner), HTMX_NODE(files));
    }

    if (attachments) {
        g_autoptr(HtmxLabel) pick = htmx_label_new_with_text("Attach");
        g_autoptr(HtmxInput) picker = htmx_input_new(HTMX_INPUT_FILE);

        htmx_element_add_class(HTMX_ELEMENT(pick), "btn");
        htmx_element_add_class(HTMX_ELEMENT(pick), "attach-pick");
        htmx_element_set_attribute(HTMX_ELEMENT(pick), "title",
                                   "Send files with this message "
                                   "(or paste or drop them here)");

        htmx_input_set_name(picker, "file");
        htmx_element_set_id(HTMX_ELEMENT(picker), "composer-files");
        htmx_element_set_attribute(HTMX_ELEMENT(picker), "multiple",
                                   "multiple");
        htmx_element_set_attribute(HTMX_ELEMENT(picker), "hidden", "hidden");
        htmx_node_add_child(HTMX_NODE(pick), HTMX_NODE(picker));
        htmx_node_add_child(HTMX_NODE(inner), HTMX_NODE(pick));
    }

    {
        g_autoptr(HtmxButton) send = clawt_web_button("Send", "primary");

        /*
         * Explicitly a submit. htmx_button_new_with_label() makes a
         * type="button", which does nothing inside a form -- so the
         * composer looked complete and Enter did nothing.
         */
        htmx_element_set_attribute(HTMX_ELEMENT(send), "type", "submit");
        htmx_node_add_child(HTMX_NODE(inner), HTMX_NODE(send));
    }

    htmx_node_add_child(HTMX_NODE(pop), HTMX_NODE(pop_inner));
    htmx_node_add_child(HTMX_NODE(foot), HTMX_NODE(pop));

    /*
     * What is waiting to go, one chip per file with an x to drop it.
     * Empty in the markup: the browser alone knows what was chosen, and
     * the script in web-ui.c draws the chips from the input itself so
     * the list cannot disagree with what will be posted.
     */
    if (attachments) {
        g_autoptr(HtmxDiv) chips = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(chips), "file-chips");
        htmx_element_set_id(HTMX_ELEMENT(chips), "composer-chips");
        htmx_element_set_attribute(HTMX_ELEMENT(chips), "aria-live",
                                   "polite");
        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(chips));

        /*
         * Multipart only when files can be chosen.  A room with no one
         * agent to file under keeps the plain encoding, and the send
         * routes read either.
         */
        htmx_element_set_attribute(HTMX_ELEMENT(form), "enctype",
                                   "multipart/form-data");
        htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-encoding",
                                   "multipart/form-data");
    }

    htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(inner));

    /*
     * Cleared after a successful send, and only then. htmx resets a form
     * on any 2xx, so a refusal that came back as a rendered page would
     * also take the text with it -- and a message lost because the daemon
     * said no is worse than the refusal.
     *
     * And only for the form's own request.  htmx events bubble, so the
     * textarea's debounced draft save also lands here; resetting on it
     * would empty the chosen files (and put the text back to what the
     * page was rendered with) a second after somebody stopped typing.
     */
    htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-on::after-request",
                               "if(event.detail.successful&&"
                               "event.detail.elt===this)this.reset()");

    htmx_element_add_class(HTMX_ELEMENT(form), "composer-form");
    htmx_node_add_child(HTMX_NODE(foot), HTMX_NODE(form));

    return g_steal_pointer(&foot);
}

/* ── The view ────────────────────────────────────────────────────── */

/*
 * A room's entry in room.list, for its members.
 *
 * Asked for at the moment it is needed rather than cached beside the
 * sidebar's set of room ids: a member added or removed while somebody
 * has the page open would otherwise be offered, or missing, until the
 * next fleet listing -- and an `@name` for somebody who has left, or a
 * file filed under an agent no longer in the room, reaches nobody with
 * nothing in the reply to say so.
 *
 * Returns: (transfer full) (nullable): the reply that owns *@members
 */
static JsonNode *
room_members(ClawtWebApp *app, const gchar *room_id, JsonArray **members)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    JsonNode *reply;
    JsonArray *rooms;
    guint i;

    *members = NULL;
    reply = clawt_web_app_call(app, "room.list",
                               clawt_web_payload_take(
                                   g_steal_pointer(&payload)));
    rooms = clawt_web_member_array(clawt_web_root(reply), "rooms");

    for (i = 0; rooms != NULL && i < json_array_get_length(rooms); i++) {
        JsonObject *room = json_array_get_object_element(rooms, i);

        if (g_strcmp0(clawt_web_member(room, "id", ""), room_id) != 0)
            continue;

        *members = clawt_web_member_array(room, "members");
        /*
         * The other fleets' agents a room that crosses fleets can name
         * (0.72.0), offered after its members.  Added to this reply's own
         * copy of the list, which nothing else reads.
         */
        {
            JsonArray *names = clawt_web_member_array(room, "mention_names");
            guint n;

            for (n = 0; *members != NULL && names != NULL && n < json_array_get_length(names); n++)
                json_array_add_string_element(*members, json_array_get_string_element(names, n));
        }
        break;
    }

    return reply;
}

/*
 * A group room's chat.
 *
 * The transcript and the composer are the agent chat's own, given the
 * room id: `room.history` takes a room directly, and `msg.send`
 * resolves a room target the same way it resolves an agent one.  What
 * a room does not have is the agent chrome -- the conversation
 * switcher is about one agent's peers.  Files can be sent only when the
 * room has exactly one agent to file them under (see room_members()).
 */
HtmxElement *
clawt_web_room_body(ClawtWebApp *app, const gchar *room_id)
{
    g_autoptr(HtmxElement) main_el = HTMX_ELEMENT(htmx_main_new());

    htmx_element_add_class(main_el, "chat");

    if (room_id == NULL) {
        clawt_web_add(main_el,
                      clawt_web_empty("No room selected",
                                      "Pick one from the sidebar."));

        return g_steal_pointer(&main_el);
    }

    /*
     * A conversation with another fleet's agent says so above it, every
     * time: what is written here leaves this fleet (0.68.0).  The line is
     * the library's, so the three clients say the same thing.
     */
    if (clawt_fed_room_parse(room_id, NULL, NULL, NULL)
        || clawt_fed_shared_room_parse(room_id, NULL, NULL)) {
        g_autoptr(JsonNode) list = clawt_web_app_call(app, "agent.list", NULL);
        g_autofree gchar *line = clawt_fed_room_banner(
            room_id, clawt_web_member_array(clawt_web_root(list), "fleets"));
        g_autoptr(HtmxDiv) banner = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(banner), "fed-banner");
        htmx_node_set_text_content(HTMX_NODE(banner), line);
        htmx_node_add_child(HTMX_NODE(main_el), HTMX_NODE(banner));
    }

    {
        g_autoptr(HtmxDiv) body = htmx_div_new();
        g_autoptr(HtmxButton) pill = htmx_button_new_with_label("New messages");

        htmx_element_add_class(HTMX_ELEMENT(body), "chat-body");
        htmx_element_add_class(HTMX_ELEMENT(pill), "jump-pill");
        htmx_element_set_id(HTMX_ELEMENT(pill), "jump-pill");
        htmx_element_set_attribute(HTMX_ELEMENT(pill), "type", "button");
        htmx_element_set_attribute(HTMX_ELEMENT(pill), "aria-label",
                                   "Jump to the newest message");

        clawt_web_add(body, transcript(app, room_id, TRUE, FALSE, NULL,
                                       NULL));
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(pill));
        htmx_node_add_child(HTMX_NODE(main_el), HTMX_NODE(body));
    }

    /*
     * The roster, for the `@` completion.  Asked for at render time
     * rather than cached beside the sidebar's set of room ids: a member
     * added or removed while somebody has the page open would otherwise
     * be offered, or missing, until the next fleet listing -- and an
     * `@name` for somebody who has left reaches nobody with nothing in
     * the reply to say so.
     */
    {
        JsonArray *members = NULL;
        g_autoptr(JsonNode) reply = room_members(app, room_id, &members);
        g_autofree gchar *file_agent = clawt_web_room_file_agent(members);

        /*
         * Attach only when the room has exactly one agent to file the
         * upload under: attachment.put writes into one agent's
         * exchange, and in a room of several the others could not open
         * what they were sent.
         */
        clawt_web_add(main_el,
                      composer_for(app, "r", room_id, FALSE,
                                   file_agent != NULL, members, NULL));
    }

    return g_steal_pointer(&main_el);
}

/*
 * Tab text: the name, an unread count when there is one, and how long
 * ago the session was touched.  last_ts is seconds.
 */
static gchar *
session_activity_label(const gchar *name, gint64 last_ts, gint64 unread)
{
    g_autofree gchar *base = NULL;
    g_autofree gchar *ago = NULL;

    if (unread > 0)
        base = g_strdup_printf("%s (%" G_GINT64_FORMAT ")", name, unread);
    else
        base = g_strdup(name != NULL ? name : "session");

    if (last_ts <= 0)
        return g_steal_pointer(&base);

    ago = clawt_time_ago_label(last_ts * G_USEC_PER_SEC, g_get_real_time());

    if (ago == NULL || ago[0] == '\0')
        return g_steal_pointer(&base);

    return g_strdup_printf("%s · %s", base, ago);
}

/*
 * Named sessions for this agent.
 *
 * Always drawn when an agent is selected, including one with none yet:
 * New session has to be reachable before the first one exists. The
 * sentence on that control is the whole of what a new session does and
 * does not keep to itself.
 */
static HtmxElement *
session_switcher(ClawtWebApp *app, const gchar *agent_id,
                 const gchar *session_room)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *sessions;
    g_autoptr(HtmxDiv) bar = htmx_div_new();
    g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL, FALSE);
    g_autofree gchar *own = g_strdup_printf("/a/%s/chat", escaped);
    g_autofree gchar *action = g_strdup_printf("/a/%s/session", escaped);
    guint i;

    clawt_web_payload_set(payload, "agent", agent_id);
    reply = clawt_web_app_call(app, "session.list",
                               clawt_web_payload_take(g_steal_pointer(&payload)));
    sessions = clawt_web_member_array(clawt_web_root(reply), "sessions");

    htmx_element_add_class(HTMX_ELEMENT(bar), "tabs");
    htmx_element_add_class(HTMX_ELEMENT(bar), "session-switcher");
    htmx_element_set_id(HTMX_ELEMENT(bar), "session-switcher");

    {
        g_autofree gchar *url = NULL;

        if (session_room != NULL && session_room[0] != '\0') {
            g_autofree gchar *quoted = g_uri_escape_string(session_room,
                                                           NULL, FALSE);

            url = g_strdup_printf("/f/a/%s/sessions?session=%s", escaped,
                                  quoted);
        } else {
            url = g_strdup_printf("/f/a/%s/sessions", escaped);
        }

        /*
         * sse:session, not sse:session.created: the dot would be a
         * class selector and the trigger would never fire.  outerHTML
         * so the replacement carries the same trigger.
         */
        htmx_element_set_attribute(HTMX_ELEMENT(bar), "hx-get", url);
        htmx_element_set_attribute(HTMX_ELEMENT(bar), "hx-trigger",
                                   "sse:session");
        htmx_element_set_attribute(HTMX_ELEMENT(bar), "hx-swap", "outerHTML");
    }

    {
        g_autoptr(HtmxA) link = htmx_a_new_with_href(own);

        htmx_element_add_class(HTMX_ELEMENT(link), "tab");
        htmx_node_set_text_content(HTMX_NODE(link), "Main");

        if (session_room == NULL || session_room[0] == '\0')
            htmx_element_set_attribute(HTMX_ELEMENT(link), "aria-current",
                                       "page");

        htmx_node_add_child(HTMX_NODE(bar), HTMX_NODE(link));
    }

    for (i = 0; sessions != NULL && i < json_array_get_length(sessions); i++) {
        JsonObject *one = json_array_get_object_element(sessions, i);
        const gchar *room = clawt_web_member(one, "room", "");
        const gchar *name = clawt_web_member(one, "name", "session");
        gint64 unread = clawt_web_member_int(one, "unread", 0);
        gint64 last_ts = clawt_web_member_int(one, "last_ts", 0);
        g_autofree gchar *label = session_activity_label(name, last_ts,
                                                         unread);
        g_autofree gchar *lineage = clawt_session_lineage_label(one);
        g_autofree gchar *quoted = g_uri_escape_string(room, NULL, FALSE);
        g_autofree gchar *href = g_strdup_printf("/a/%s/chat?session=%s",
                                                 escaped, quoted);
        g_autoptr(HtmxA) link = htmx_a_new_with_href(href);

        htmx_element_add_class(HTMX_ELEMENT(link), "tab");
        htmx_node_set_text_content(HTMX_NODE(link), label);

        /* A fork says where it came from (#152), as text and on hover. */
        if (lineage != NULL) {
            g_autoptr(HtmxSpan) from = htmx_span_new();

            htmx_element_add_class(HTMX_ELEMENT(from), "session-lineage");
            htmx_node_set_text_content(HTMX_NODE(from), lineage);
            htmx_node_add_child(HTMX_NODE(link), HTMX_NODE(from));
            htmx_element_set_attribute(HTMX_ELEMENT(link), "title", lineage);
        }

        if (g_strcmp0(session_room, room) == 0)
            htmx_element_set_attribute(HTMX_ELEMENT(link), "aria-current",
                                       "page");

        htmx_node_add_child(HTMX_NODE(bar), HTMX_NODE(link));
    }

    /*
     * New session. The sentence is the dialog: what stays the agent's
     * and what this conversation keeps for itself.
     */
    {
        g_autoptr(HtmxForm) form = clawt_web_form(action);
        g_autoptr(HtmxDiv) note = htmx_div_new();

        htmx_element_add_class(HTMX_ELEMENT(form), "session-new");
        clawt_web_add(form, htmx_input_new_hidden("op", "new"));
        htmx_node_set_text_content(
            HTMX_NODE(note),
            "Persona, memories, skills and tasks are shared. This "
            "session has its own history and CLI context.");
        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(note));
        clawt_web_add(form, htmx_input_new_text("name"));

        {
            g_autoptr(HtmxButton) open = clawt_web_button("New session",
                                                          "primary");

            htmx_element_set_attribute(HTMX_ELEMENT(open), "type", "submit");
            htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(open));
        }

        htmx_node_add_child(HTMX_NODE(bar), HTMX_NODE(form));
    }

    if (session_room != NULL && session_room[0] != '\0') {
        g_auto(GStrv) parts = g_strsplit(session_room, ":", 3);
        const gchar *sid = (parts != NULL && g_strv_length(parts) == 3)
            ? parts[2] : NULL;
        const gchar *name = "this session";
        g_autoptr(HtmxForm) rename = clawt_web_form(action);
        g_autoptr(HtmxForm) archive = clawt_web_form(action);
        g_autoptr(HtmxForm) delete_form = clawt_web_form(action);
        g_autoptr(HtmxElement) remove = HTMX_ELEMENT(htmx_details_new());

        for (i = 0; sessions != NULL &&
             i < json_array_get_length(sessions); i++) {
            JsonObject *one = json_array_get_object_element(sessions, i);

            if (g_strcmp0(clawt_web_member(one, "room", ""),
                          session_room) == 0)
                name = clawt_web_member(one, "name", name);
        }

        if (sid != NULL) {
            clawt_web_add(rename, htmx_input_new_hidden("op", "rename"));
            clawt_web_add(rename, htmx_input_new_hidden("sid", sid));
            clawt_web_add(rename,
                          htmx_input_new_hidden("session", session_room));
            clawt_web_add(rename, htmx_input_new_text("name"));

            {
                g_autoptr(HtmxButton) button = clawt_web_button("Rename",
                                                                NULL);

                htmx_element_set_attribute(HTMX_ELEMENT(button), "type",
                                           "submit");
                htmx_node_add_child(HTMX_NODE(rename), HTMX_NODE(button));
            }

            clawt_web_add(archive, htmx_input_new_hidden("op", "archive"));
            clawt_web_add(archive, htmx_input_new_hidden("sid", sid));

            {
                g_autoptr(HtmxButton) button = clawt_web_button("Archive",
                                                                NULL);

                htmx_element_set_attribute(HTMX_ELEMENT(button), "type",
                                           "submit");
                htmx_node_add_child(HTMX_NODE(archive), HTMX_NODE(button));
            }

            clawt_web_add(delete_form, htmx_input_new_hidden("op", "delete"));
            clawt_web_add(delete_form, htmx_input_new_hidden("sid", sid));
            clawt_web_add(delete_form,
                          htmx_input_new_hidden("confirm", "true"));

            /*
             * Behind a disclosure, so nothing is deleted by one press and
             * the second one works without a script.  The button used to
             * delete at once beside a sentence saying to send it again
             * with confirm (VENTURE #1002).
             */
            {
                g_autofree gchar *loss = g_strdup_printf(
                    "Delete \"%s\"? The transcript and the libreclaw "
                    "conversation cannot come back.",
                    name);
                g_autoptr(HtmxButton) button =
                    clawt_web_button("Delete for good", "danger");
                g_autoptr(HtmxElement) summary =
                    HTMX_ELEMENT(htmx_summary_new());

                htmx_element_add_class(remove, "session-delete");
                htmx_element_add_class(summary, "btn");
                htmx_element_add_class(summary, "btn-danger");
                htmx_node_set_text_content(HTMX_NODE(summary), "Delete");
                htmx_node_add_child(HTMX_NODE(remove), HTMX_NODE(summary));

                clawt_web_add(delete_form, clawt_web_text(loss, "small"));
                htmx_element_set_attribute(HTMX_ELEMENT(button), "type",
                                           "submit");
                htmx_node_add_child(HTMX_NODE(delete_form), HTMX_NODE(button));
                htmx_node_add_child(HTMX_NODE(remove), HTMX_NODE(delete_form));
            }

            htmx_node_add_child(HTMX_NODE(bar), HTMX_NODE(rename));
            htmx_node_add_child(HTMX_NODE(bar), HTMX_NODE(archive));
            htmx_node_add_child(HTMX_NODE(bar), HTMX_NODE(remove));
        }
    }

    return HTMX_ELEMENT(g_steal_pointer(&bar));
}

HtmxElement *
clawt_web_chat_body_full(ClawtWebApp *app, const gchar *agent_id,
                         gboolean cleared, const gchar *peer,
                         const gchar *session_room)
{
    g_autoptr(HtmxElement) main_el = HTMX_ELEMENT(htmx_main_new());
    gboolean in_session = session_room != NULL && session_room[0] != '\0';

    htmx_element_add_class(main_el, "chat");

    if (agent_id == NULL) {
        clawt_web_add(main_el,
                      clawt_web_empty("No agent selected",
                                      "Pick one from the sidebar."));

        return g_steal_pointer(&main_el);
    }

    /*
     * The transcript and the pill share a wrapper so the pill can be
     * positioned against the transcript rather than the window: it
     * should sit just above the composer, not float in the middle of a
     * tall screen. The wrapper is also what survives the transcript
     * being swapped out from under it on every fleet event -- the pill
     * is outside the swap target on purpose, so its state is not thrown
     * away by the arrival that set it.
     */
    /*
     * Named sessions first, including an agent that has none yet: New
     * session has to be reachable before the first one exists. The peer
     * switcher still answers NULL when there is nobody else, and handing
     * that on was a critical on every chat page.
     *
     * A session room is not a peer. Passing it as the current peer keeps
     * the Chat tab from claiming the page while a named session is open.
     */
    {
        HtmxElement *peers;

        clawt_web_add(main_el, session_switcher(app, agent_id, session_room));

        peers = conversation_switcher(app, agent_id,
                                      in_session ? session_room : peer);

        if (peers != NULL)
            clawt_web_add(main_el, peers);
    }

    {
        g_autoptr(HtmxDiv) body = htmx_div_new();
        g_autoptr(HtmxButton) pill = htmx_button_new_with_label("New messages");

        htmx_element_add_class(HTMX_ELEMENT(body), "chat-body");

        htmx_element_add_class(HTMX_ELEMENT(pill), "jump-pill");
        htmx_element_set_id(HTMX_ELEMENT(pill), "jump-pill");
        htmx_element_set_attribute(HTMX_ELEMENT(pill), "type", "button");
        /*
         * Words rather than a bare arrow, for the reason the GTK client
         * gives: an arrow says "go down", which the scrollbar already
         * says. What was missing is "something is down there".
         */
        htmx_element_set_attribute(HTMX_ELEMENT(pill), "aria-label",
                                   "Jump to the newest message");

        clawt_web_add(body, transcript(app, agent_id, FALSE, cleared,
                                       in_session ? NULL : peer,
                                       session_room));
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(pill));
        htmx_node_add_child(HTMX_NODE(main_el), HTMX_NODE(body));
    }

    /*
     * Where "View exchange" loads its list, beside the transcript and
     * outside the element every fleet event swaps, so the panel stays
     * open while the conversation updates.  Empty, and so hidden, until
     * somebody asks.
     */
    if (peer != NULL && !in_session) {
        g_autoptr(HtmxElement) panel = HTMX_ELEMENT(htmx_aside_new());

        htmx_element_set_id(panel, "exchange-panel");
        htmx_element_add_class(panel, "exchange-panel");
        htmx_node_add_child(HTMX_NODE(main_el), HTMX_NODE(panel));
    }

    /*
     * A peer conversation is read-only: the composer sends a message to
     * the agent, which would land in the operator's own chat while a
     * different one was on screen. Said rather than left blank -- an
     * absent composer reads as the page having failed to render.
     */
    if (peer == NULL || in_session) {
        /*
         * Whether it is mid-turn, so Stop is drawn only when there is
         * something to stop -- and only for a runtime that can be
         * interrupted. An embedded agent takes its turn inside the
         * daemon, where the only process to signal is the daemon
         * itself, so it declares no `interrupt` and must not be offered
         * a button that would refuse.
         */
        g_autoptr(JsonNode) known = clawt_web_find_agent(app, agent_id);
        JsonObject *info = clawt_web_member_object(clawt_web_root(known),
                                                   "agent");
        gboolean busy = info != NULL &&
                        clawt_web_member_bool(info, "busy", FALSE) &&
                        strstr(clawt_web_member(info, "caps", ""),
                               "interrupt") != NULL;

        clawt_web_add(main_el,
                      composer_for(app, "a", agent_id, busy, TRUE, NULL,
                                   session_room));
    }
    else
        clawt_web_add(main_el, clawt_web_text(
            "You are reading a conversation between two agents. Send to "
            "this one from its own chat.", "lede"));

    return g_steal_pointer(&main_el);
}

HtmxElement *
clawt_web_chat_body(ClawtWebApp *app, const gchar *agent_id)
{
    return clawt_web_chat_body_full(app, agent_id, FALSE, NULL, NULL);
}


/*
 * One frame, one agent, one sentence afterwards.
 */
static HtmxResponse *
simple_agent_action(ClawtWebApp *app, HtmxRequest *request,
                    const gchar *agent_id, const gchar *kind,
                    const gchar *done)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;

    clawt_web_payload_set(payload, "agent", agent_id);

    reply = clawt_web_app_call(app, kind,
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        return clawt_web_error_page(app, request, agent_id,
                                    CLAWT_PAGE_CHAT,
                                    clawt_web_app_last_error(app));

    return clawt_web_after_action(app, request, agent_id,
                                  CLAWT_PAGE_CHAT, done);
}

/*
 * The word after the command, or NULL.
 */
static gchar *
command_argument(const gchar *text)
{
    const gchar *space = strchr(text, ' ');

    if (space == NULL)
        return NULL;

    {
        g_autofree gchar *rest = g_strdup(space + 1);

        g_strstrip(rest);

        if (*rest == '\0')
            return NULL;

        return g_steal_pointer(&rest);
    }
}

static ClawtExportFormat
format_from_word(const gchar *word)
{
    if (g_strcmp0(word, "org") == 0)
        return CLAWT_EXPORT_ORG;
    if (g_strcmp0(word, "text") == 0 || g_strcmp0(word, "plain") == 0)
        return CLAWT_EXPORT_PLAIN;

    return CLAWT_EXPORT_MARKDOWN;
}

/*
 * The conversation as a document.
 *
 * Built through clawt_export_transcript() rather than by formatting the
 * reply here, so the web client's export is the same bytes the GTK
 * client's is. Two renderers would differ the first time either changed.
 */
static gchar *session_sid_for(const gchar *room, const gchar *agent_id);

static gchar *
conversation_document(ClawtWebApp *app, const gchar *agent_id,
                      const gchar *session_room, ClawtExportFormat format,
                      GError **error)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GPtrArray) messages =
        g_ptr_array_new_with_free_func((GDestroyNotify)clawt_message_free);
    g_autofree gchar *sid = session_sid_for(session_room, agent_id);
    JsonObject *root;
    JsonArray *list;
    const gchar *room;
    guint i;

    clawt_web_payload_set(payload, "room", sid != NULL ? session_room
                                                       : agent_id);
    clawt_web_payload_set(payload, "as", "user");
    clawt_web_payload_set_int(payload, "limit", 1000);

    reply = clawt_web_app_call(app, "room.history",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    /* An empty document would claim that nothing was ever said. */
    if (reply == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            clawt_web_app_last_error(app));
        return NULL;
    }

    root = clawt_web_root(reply);
    list = clawt_web_member_array(root, "messages");
    room = clawt_web_member(root, "room", agent_id);

    for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
        JsonObject *item = json_array_get_object_element(list, i);
        ClawtMessage *message = clawt_message_new(
            room, clawt_web_member(item, "sender", "?"),
            clawt_web_member(item, "body", ""));

        /* clawt_message_new() stamps now; when it was sent is the record */
        clawt_message_set_timestamp(message,
                                    clawt_web_member_int(item, "ts", 0));
        g_ptr_array_add(messages, message);
    }

    return clawt_export_transcript(room, messages, format, error);
}

/*
 * The session a composer post is about.
 *
 * The query string first: the agent composer posts multipart, and a
 * hidden field in that body is not a form value. A urlencoded form, the
 * session bar, still carries it as a field.
 */
static const gchar *
posted_session(HtmxRequest *request)
{
    const gchar *session = htmx_request_get_query_param(request, "session");

    if (session == NULL || session[0] == '\0')
        session = clawt_web_form_value(request, "session");

    if (session == NULL || session[0] == '\0')
        return NULL;

    return session;
}

/*
 * session:<agent>:<sid>, and only for this agent.
 *
 * A query string is caller-controlled, so a room that is not one of
 * this agent's sessions is not a send target.
 *
 * Returns: (transfer full) (nullable): the sid
 */
static gchar *
session_sid_for(const gchar *room, const gchar *agent_id)
{
    g_auto(GStrv) parts = NULL;

    if (room == NULL || agent_id == NULL)
        return NULL;

    parts = g_strsplit(room, ":", 3);

    if (parts == NULL || g_strv_length(parts) != 3)
        return NULL;

    if (g_strcmp0(parts[0], "session") != 0 ||
        g_strcmp0(parts[1], agent_id) != 0 ||
        parts[2][0] == '\0' ||
        strchr(parts[2], ':') != NULL)
        return NULL;

    return g_strdup(parts[2]);
}

/* Back to this agent's chat, on one session when there is one. */
static HtmxResponse *
chat_hx_redirect(const gchar *agent_id, const gchar *session_room)
{
    g_autofree gchar *escaped = g_uri_escape_string(agent_id != NULL
                                                        ? agent_id : "",
                                                    NULL, FALSE);
    g_autofree gchar *url = NULL;
    HtmxResponse *response;

    if (session_room != NULL && session_room[0] != '\0') {
        g_autofree gchar *quoted = g_uri_escape_string(session_room, NULL,
                                                       FALSE);

        url = g_strdup_printf("/a/%s/chat?session=%s", escaped, quoted);
    } else {
        url = g_strdup_printf("/a/%s/chat", escaped);
    }

    response = htmx_response_new();
    htmx_response_set_status(response, 204);
    htmx_response_add_header(response, "HX-Redirect", url);

    return response;
}

/* The name on the row, or the sid when the row has none. */
static gchar *
session_name_for(ClawtWebApp *app, const gchar *agent_id, const gchar *sid)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *sessions;
    guint i;

    clawt_web_payload_set(payload, "agent", agent_id);
    reply = clawt_web_app_call(app, "session.list",
                               clawt_web_payload_take(
                                   g_steal_pointer(&payload)));
    sessions = clawt_web_member_array(clawt_web_root(reply), "sessions");

    for (i = 0; sessions != NULL && i < json_array_get_length(sessions); i++) {
        JsonObject *one = json_array_get_object_element(sessions, i);

        if (g_strcmp0(clawt_web_member(one, "sid", ""), sid) == 0)
            return g_strdup(clawt_web_member(one, "name", sid));
    }

    return g_strdup(sid);
}

/*
 * One session.* call, then the chat it belongs on.
 *
 * session.new opens the room the daemon just made. The others stay on
 * @stay_room, which is NULL once the session is gone.
 */
static HtmxResponse *
session_call(ClawtWebApp *app, HtmxRequest *request, const gchar *agent_id,
             const gchar *kind, const gchar *sid, const gchar *name,
             gboolean confirm, const gchar *stay_room)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;

    clawt_web_payload_set(payload, "agent", agent_id);
    clawt_web_payload_set(payload, "sid", sid);
    clawt_web_payload_set(payload, "name", name);

    if (confirm)
        clawt_web_payload_set(payload, "confirm", "true");

    reply = clawt_web_app_call(app, kind,
                               clawt_web_payload_take(
                                   g_steal_pointer(&payload)));

    if (reply == NULL)
        return clawt_web_error_page(app, request, agent_id, CLAWT_PAGE_CHAT,
                                    clawt_web_app_last_error(app));

    if (g_strcmp0(kind, "session.new") == 0)
        return chat_hx_redirect(agent_id,
                                clawt_web_member(clawt_web_root(reply),
                                                 "room", NULL));

    return chat_hx_redirect(agent_id, stay_room);
}

/* /session, the same verbs the GTK composer answers. */
static HtmxResponse *
session_slash(ClawtWebApp *app, HtmxRequest *request, const gchar *agent_id,
              const gchar *argument)
{
    g_autofree gchar *word = NULL;
    g_autofree gchar *rest = NULL;
    const gchar *session = posted_session(request);
    g_autofree gchar *sid = session_sid_for(session, agent_id);

    if (argument == NULL || g_strcmp0(argument, "list") == 0) {
        g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
        g_autoptr(JsonNode) reply = NULL;
        JsonArray *sessions;
        GString *text;
        guint i;

        clawt_web_payload_set(payload, "agent", agent_id);
        reply = clawt_web_app_call(app, "session.list",
                                   clawt_web_payload_take(
                                       g_steal_pointer(&payload)));

        if (reply == NULL)
            return clawt_web_error_page(app, request, agent_id,
                                        CLAWT_PAGE_CHAT,
                                        clawt_web_app_last_error(app));

        sessions = clawt_web_member_array(clawt_web_root(reply), "sessions");
        text = g_string_new("Named sessions:");

        if (sessions == NULL || json_array_get_length(sessions) == 0)
            g_string_append(text, " none. /session new opens one.");

        for (i = 0; sessions != NULL &&
             i < json_array_get_length(sessions); i++) {
            JsonObject *one = json_array_get_object_element(sessions, i);

            g_string_append_printf(
                text, "\n%s (%" G_GINT64_FORMAT " unread) %s",
                clawt_web_member(one, "name", "session"),
                clawt_web_member_int(one, "unread", 0),
                clawt_web_member(one, "sid", ""));
        }

        {
            g_autofree gchar *note = g_string_free(text, FALSE);

            return clawt_web_after_action(app, request, agent_id,
                                          CLAWT_PAGE_CHAT, note);
        }
    }

    {
        const gchar *space = strchr(argument, ' ');

        word = (space != NULL)
            ? g_strndup(argument, (gsize)(space - argument))
            : g_strdup(argument);

        if (space != NULL) {
            rest = g_strdup(space + 1);
            g_strstrip(rest);

            if (rest[0] == '\0')
                g_clear_pointer(&rest, g_free);
        }
    }

    if (g_strcmp0(word, "new") == 0)
        return session_call(app, request, agent_id, "session.new", NULL,
                            rest, FALSE, NULL);

    if (sid == NULL && (g_strcmp0(word, "rename") == 0 ||
                        g_strcmp0(word, "archive") == 0 ||
                        g_strcmp0(word, "delete") == 0))
        return clawt_web_error_page(app, request, agent_id, CLAWT_PAGE_CHAT,
                                    "Open a named session first.");

    if (g_strcmp0(word, "rename") == 0) {
        if (rest == NULL)
            return clawt_web_error_page(app, request, agent_id,
                                        CLAWT_PAGE_CHAT,
                                        "Type /session rename <name>.");

        return session_call(app, request, agent_id, "session.rename", sid,
                            rest, FALSE, session);
    }

    if (g_strcmp0(word, "archive") == 0)
        return session_call(app, request, agent_id, "session.archive", sid,
                            NULL, FALSE, NULL);

    if (g_strcmp0(word, "delete") == 0) {
        g_autofree gchar *name = session_name_for(app, agent_id, sid);

        if (g_strcmp0(rest, "confirm") != 0) {
            g_autofree gchar *loss = g_strdup_printf(
                "Delete \"%s\"? The transcript and the libreclaw "
                "conversation cannot come back. Send again with confirm.",
                name);

            return clawt_web_error_page(app, request, agent_id,
                                        CLAWT_PAGE_CHAT, loss);
        }

        return session_call(app, request, agent_id, "session.delete", sid,
                            NULL, TRUE, NULL);
    }

    return clawt_web_error_page(
        app, request, agent_id, CLAWT_PAGE_CHAT,
        "/session new|<name>, rename <name>, archive, delete");
}

static HtmxResponse *
run_command(ClawtWebApp *app, HtmxRequest *request, const gchar *agent_id,
            const gchar *room_id, const gchar *text)
{
    g_autofree gchar *argument = command_argument(text);
    g_autofree gchar *verb = NULL;

    {
        const gchar *space = strchr(text, ' ');

        verb = (space != NULL) ? g_strndup(text, (gsize)(space - text))
                               : g_strdup(text);
    }

    /*
     * ── The fleet-wide ones, which need no agent ──
     *
     * Hoisted above the guard below so that they answer in a room too.
     * Each goes to a page that is about the fleet rather than about one
     * agent: /help is this table, /agents lists everybody, and /recall
     * searches every room -- its own comment in the GTK client says it
     * "is not about one agent", which was true there while the command
     * was nonetheless refused in a room.
     */
    if (g_strcmp0(verb, "/flow") == 0) {
        g_autofree gchar *url = clawt_web_agent_url(agent_id,
                                                    CLAWT_PAGE_FLOW);

        return clawt_web_redirect(request, url);
    }

    if (g_strcmp0(verb, "/tasks") == 0) {
        g_autofree gchar *url = clawt_web_agent_url(agent_id,
                                                    CLAWT_PAGE_TASKS);

        return clawt_web_redirect(request, url);
    }

    if (g_strcmp0(verb, "/new") == 0)
        return clawt_web_redirect(request, "/new");

    if (g_strcmp0(verb, "/agents") == 0)
        return clawt_web_redirect(request, "/fleet");

    if (g_strcmp0(verb, "/recall") == 0) {
        g_autofree gchar *query = (argument != NULL)
            ? g_uri_escape_string(argument, NULL, FALSE) : NULL;
        g_autofree gchar *url = g_strdup_printf(
            "/memory?q=%s", query != NULL ? query : "");

        return clawt_web_redirect(request, url);
    }

    if (g_strcmp0(verb, "/help") == 0) {
        g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
        g_autoptr(HtmxDiv) pad = htmx_div_new();
        g_autoptr(HtmxDiv) card = clawt_web_card(
            "Commands",
            "Typed into the message box. They act on the agent or on this "
            "page; nothing here is sent to the agent.");
        HtmxElement *body = clawt_web_card_body(card);
        g_autofree gchar *html = NULL;
        guint i;

        htmx_element_add_class(view, "view");
        htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");

        for (i = 0; i < G_N_ELEMENTS(commands); i++) {
            g_autofree gchar *name = commands[i].argument != NULL
                ? g_strdup_printf("%s %s", commands[i].name,
                                  commands[i].argument)
                : g_strdup(commands[i].name);

            clawt_web_add(body, clawt_web_row(name, commands[i].summary));
        }

        {
            /*
             * Back to wherever this was typed.  A room has no agent
             * URL, and clawt_web_agent_url(NULL) would send somebody to
             * a chat with nobody in it rather than to the conversation
             * they were reading.
             */
            g_autofree gchar *escaped = (agent_id == NULL && room_id != NULL)
                ? g_uri_escape_string(room_id, NULL, FALSE) : NULL;
            g_autofree gchar *back = (escaped != NULL)
                ? g_strdup_printf("/r/%s", escaped)
                : clawt_web_agent_url(agent_id, CLAWT_PAGE_CHAT);
            g_autoptr(HtmxA) link = htmx_a_new_with_href(back);

            htmx_element_add_class(HTMX_ELEMENT(link), "btn");
            htmx_node_set_text_content(HTMX_NODE(link), "Back to the chat");
            htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(link));
        }

        htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(card));
        htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

        html = clawt_web_page(app, agent_id, CLAWT_PAGE_CHAT, view,
                              request);

        return clawt_web_html_response(html);
    }

    /*
     * ── Everything else is about one agent ──
     *
     * The same sentence the GTK client uses, because it is the same
     * refusal: a room is several agents, and a command that acts on one
     * has nobody to act on.  Said on the room's own page rather than by
     * redirecting somewhere -- being moved off the conversation is not
     * an explanation.
     */
    if (agent_id == NULL) {
        gsize k;
        gboolean known = FALSE;

        if (room_id == NULL)
            return clawt_web_redirect(request, "/");

        for (k = 0; k < G_N_ELEMENTS(commands); k++) {
            if (g_strcmp0(commands[k].name, verb) == 0) {
                known = TRUE;
                break;
            }
        }

        /*
         * A typo is a typo wherever it was typed, and saying it is
         * about one agent would send somebody looking for an agent to
         * run `/halp` on.  Checked only here, so that an agent page
         * answers exactly as it did -- there, a verb missing from this
         * table may still be one of that agent's skills.
         */
        if (!known) {
            g_autofree gchar *unknown = g_strdup_printf(
                "No such command: %s. Try /help.", verb);

            return clawt_web_room_notice(app, request, room_id, unknown,
                                         "bad");
        }

        return clawt_web_room_notice(
            app, request, room_id,
            "That command is about one agent, and a room is several. "
            "Pick an agent from the sidebar.", "bad");
    }

    /* ── Things to do to the agent ── */

    if (g_strcmp0(verb, "/start") == 0)
        return simple_agent_action(app, request, agent_id, "agent.start",
                                   "Starting.");

    if (g_strcmp0(verb, "/stop") == 0)
        return simple_agent_action(app, request, agent_id, "agent.stop",
                                   "Stopped.");

    if (g_strcmp0(verb, "/restart") == 0)
        return simple_agent_action(app, request, agent_id, "agent.restart",
                                   "Restarting.");

    if (g_strcmp0(verb, "/interrupt") == 0)
        return clawt_web_chat_interrupt(app, request, agent_id);

    if (g_strcmp0(verb, "/reset") == 0) {
        const gchar *session = posted_session(request);
        g_autofree gchar *sid = session_sid_for(session, agent_id);

        /*
         * A named session drops that one libreclaw conversation. The
         * main room keeps today's agent.reset, which clears every one.
         */
        if (sid != NULL) {
            g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
            g_autoptr(JsonNode) reply = NULL;
            g_autofree gchar *name = session_name_for(app, agent_id, sid);
            g_autofree gchar *note = NULL;

            clawt_web_payload_set(payload, "agent", agent_id);
            clawt_web_payload_set(payload, "sid", sid);
            reply = clawt_web_app_call(app, "session.reset",
                                       clawt_web_payload_take(
                                           g_steal_pointer(&payload)));

            if (reply == NULL)
                return clawt_web_error_page(app, request, agent_id,
                                            CLAWT_PAGE_CHAT,
                                            clawt_web_app_last_error(app));

            note = g_strdup_printf(
                "Session \"%s\" reset. The main conversation was not "
                "cleared.",
                name);

            return clawt_web_after_action(app, request, agent_id,
                                          CLAWT_PAGE_CHAT, note);
        }

        return simple_agent_action(app, request, agent_id, "agent.reset",
                                   "Session cleared.");
    }

    /* ── Going somewhere ── */

    if (g_strcmp0(verb, "/files") == 0 || g_strcmp0(verb, "/memory") == 0 ||
        g_strcmp0(verb, "/edit") == 0) {
        g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL,
                                                        FALSE);
        g_autofree gchar *url = NULL;

        if (g_strcmp0(verb, "/memory") == 0) {
            g_autofree gchar *query = (argument != NULL)
                ? g_uri_escape_string(argument, NULL, FALSE) : NULL;

            url = g_strdup_printf("/a/%s/memories?q=%s", escaped,
                                  query != NULL ? query : "");
        } else if (g_strcmp0(verb, "/edit") == 0 && argument != NULL) {
            g_autofree gchar *file = g_uri_escape_string(argument, NULL,
                                                         FALSE);

            url = g_strdup_printf("/a/%s/file?name=%s", escaped, file);
        } else {
            url = g_strdup_printf("/a/%s/files", escaped);
        }

        return clawt_web_redirect(request, url);
    }

    if (g_strcmp0(verb, "/compose") == 0) {
        g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL,
                                                        FALSE);
        const gchar *session = posted_session(request);
        g_autofree gchar *sid = session_sid_for(session, agent_id);
        g_autofree gchar *url = NULL;

        if (sid != NULL) {
            g_autofree gchar *quoted = g_uri_escape_string(session, NULL,
                                                           FALSE);

            url = g_strdup_printf("/a/%s/compose?session=%s", escaped,
                                  quoted);
        } else {
            url = g_strdup_printf("/a/%s/compose", escaped);
        }

        return clawt_web_redirect(request, url);
    }

    if (g_strcmp0(verb, "/attach") == 0)
        return clawt_web_after_action(
            app, request, agent_id, CLAWT_PAGE_CHAT,
            "Use Attach beside Send, or paste or drop files on the "
            "message box. They go with the message you send: each is "
            "saved to the agent's workspace and named in the message "
            "with both paths, because its own tools run on the host "
            "and only clawtilla_computer_exec enters its computer.");

    /* ── The conversation itself ── */

    if (g_strcmp0(verb, "/export") == 0 || g_strcmp0(verb, "/copy") == 0) {
        g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL,
                                                        FALSE);
        const gchar *session = posted_session(request);
        g_autofree gchar *sid = session_sid_for(session, agent_id);
        g_autofree gchar *url = NULL;

        if (sid != NULL) {
            g_autofree gchar *quoted = g_uri_escape_string(session, NULL,
                                                           FALSE);

            url = g_strdup_printf(
                "/a/%s/%s?format=%s&session=%s", escaped,
                g_strcmp0(verb, "/export") == 0 ? "export" : "copy",
                argument != NULL ? argument : "markdown", quoted);
        } else {
            url = g_strdup_printf(
                "/a/%s/%s?format=%s", escaped,
                g_strcmp0(verb, "/export") == 0 ? "export" : "copy",
                argument != NULL ? argument : "markdown");
        }

        return clawt_web_redirect(request, url);
    }

    if (g_strcmp0(verb, "/clear") == 0) {
        g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL,
                                                        FALSE);
        const gchar *session = posted_session(request);
        g_autofree gchar *sid = session_sid_for(session, agent_id);
        g_autofree gchar *url = NULL;

        if (sid != NULL) {
            g_autofree gchar *quoted = g_uri_escape_string(session, NULL,
                                                           FALSE);

            url = g_strdup_printf("/a/%s/chat?clear=1&session=%s", escaped,
                                  quoted);
        } else {
            url = g_strdup_printf("/a/%s/chat?clear=1", escaped);
        }

        /*
         * On screen only, exactly as in the GTK client. Nothing is sent
         * to the daemon: the transcript is the daemon's, and a command
         * that tidied the view must not be one that destroyed history.
         * /reset is the one that clears a session, and it says so.
         */
        return clawt_web_redirect(request, url);
    }

    if (g_strcmp0(verb, "/retry") == 0) {
        g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
        g_autoptr(JsonNode) reply = NULL;
        JsonArray *messages;
        g_autofree gchar *last = NULL;
        guint i;

        {
            const gchar *session = posted_session(request);
            g_autofree gchar *sid = session_sid_for(session, agent_id);

            clawt_web_payload_set(payload, "room",
                                  sid != NULL ? session : agent_id);
        }
        clawt_web_payload_set(payload, "as", "user");
        clawt_web_payload_set_int(payload, "limit", 100);

        reply = clawt_web_app_call(app, "room.history",
                                   clawt_web_payload_take(
                                       g_steal_pointer(&payload)));
        messages = clawt_web_member_array(clawt_web_root(reply), "messages");

        for (i = 0; messages != NULL && i < json_array_get_length(messages);
             i++) {
            JsonObject *message = json_array_get_object_element(messages, i);

            if (g_strcmp0(clawt_web_member(message, "sender", ""),
                          "user") != 0)
                continue;

            g_free(last);
            last = g_strdup(clawt_web_member(message, "body", ""));
        }

        if (last == NULL)
            return clawt_web_error_page(app, request, agent_id,
                                        CLAWT_PAGE_CHAT,
                                        "You have not said anything to "
                                        "this agent yet.");

        return clawt_web_send_message(app, request, agent_id, last);
    }

    /* ── Help ── */

    /*
     * Not in the table, so it may be one of this agent's skills.
     *
     * The list under the composer offers them, and sending one landed
     * here and was answered "No such command" -- so every entry the
     * popover held was one that could not be run, which for a while was
     * every entry it held at all.  The expansion is the daemon's, and
     * an unknown name comes back from it as an error naming the command
     * rather than as a message to the agent.
     */
    if (g_strcmp0(verb, "/session") == 0)
        return session_slash(app, request, agent_id, argument);

    return clawt_web_run_skill_command(app, request, agent_id, verb + 1,
                                       argument);
}

/* ── Routes ──────────────────────────────────────────────────────── */

/*
 * The conversation as a file the browser saves.
 *
 * Content-Disposition rather than a link to something on disk: the
 * machine running clawtilla-web is not necessarily the machine looking
 * at it, so "saved to ~/Documents" would be the wrong ~ .
 */
static HtmxResponse *
on_export(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *word = htmx_request_get_query_param(request, "format");
    ClawtExportFormat format = format_from_word(word);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *document = NULL;
    HtmxResponse *response;

    document = conversation_document(app, agent_id, posted_session(request),
                                    format, &error);

    if (document == NULL)
        return clawt_web_error_page(app, request, agent_id,
                                    CLAWT_PAGE_CHAT,
                                    error != NULL ? error->message
                                                  : "nothing to export");

    response = htmx_response_new_with_content(document);
    htmx_response_set_content_type(response, "text/plain; charset=utf-8");

    {
        /* The helper's extension already carries its dot. */
        g_autofree gchar *name = g_strdup_printf(
            "%s%s", agent_id, clawt_export_format_extension(format));
        g_autofree gchar *disposition = g_strdup_printf(
            "attachment; filename=\"%s\"", name);

        htmx_response_add_header(response, "Content-Disposition",
                                 disposition);
    }

    return response;
}

/*
 * The same document, shown rather than downloaded.
 *
 * /copy in the GTK client reaches the clipboard of the machine somebody
 * is sitting at. A server cannot do that for a browser it is only
 * talking to, so the honest equivalent is putting the text where it can
 * be selected -- with a button for the browsers that will let a script
 * do it.
 */
static HtmxResponse *
on_copy(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *word = htmx_request_get_query_param(request, "format");
    ClawtExportFormat format = format_from_word(word);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *document = NULL;
    g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
    g_autoptr(HtmxDiv) pad = htmx_div_new();
    g_autoptr(HtmxDiv) card = NULL;
    HtmxElement *body;
    g_autofree gchar *html = NULL;

    document = conversation_document(app, agent_id, posted_session(request),
                                    format, &error);

    if (document == NULL)
        return clawt_web_error_page(app, request, agent_id,
                                    CLAWT_PAGE_CHAT,
                                    error != NULL ? error->message
                                                  : "nothing to copy");

    htmx_element_add_class(view, "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");

    card = clawt_web_card("The conversation",
                          "Select it, or use the button.");
    body = clawt_web_card_body(card);

    {
        g_autoptr(HtmxTextarea) area = htmx_textarea_new_with_name("document");
        g_autoptr(HtmxDiv) row = htmx_div_new();
        g_autoptr(HtmxButton) copy = clawt_web_button("Copy", "primary");
        g_autofree gchar *download = NULL;
        g_autoptr(HtmxA) save = NULL;
        g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL,
                                                        FALSE);

        htmx_element_set_attribute(HTMX_ELEMENT(area), "rows", "22");
        htmx_element_set_id(HTMX_ELEMENT(area), "document");
        htmx_element_set_attribute(HTMX_ELEMENT(area), "readonly",
                                   "readonly");
        htmx_node_set_text_content(HTMX_NODE(area), document);
        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(area));

        htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
        htmx_element_set_attribute(
            HTMX_ELEMENT(copy), "onclick",
            "var d=document.getElementById('document');d.select();"
            "navigator.clipboard&&navigator.clipboard.writeText(d.value)");
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(copy));

        download = g_strdup_printf(
            "/a/%s/export?format=%s", escaped,
            format == CLAWT_EXPORT_ORG ? "org"
            : format == CLAWT_EXPORT_PLAIN ? "text" : "markdown");
        save = htmx_a_new_with_href(download);
        htmx_element_add_class(HTMX_ELEMENT(save), "btn");
        htmx_node_set_text_content(HTMX_NODE(save), "Download instead");
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(save));

        {
            g_autofree gchar *back = clawt_web_agent_url(
                agent_id, CLAWT_PAGE_CHAT);
            g_autoptr(HtmxA) link = htmx_a_new_with_href(back);

            htmx_element_add_class(HTMX_ELEMENT(link), "btn");
            htmx_node_set_text_content(HTMX_NODE(link), "Back");
            htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(link));
        }

        htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(row));
    }

    htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(card));
    htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

    html = clawt_web_page(app, agent_id, CLAWT_PAGE_CHAT, view, request);

    return clawt_web_html_response(html);
}

/*
 * A full-page box for a long message.
 *
 * /compose in the GTK client opens $EDITOR, which is a program on the
 * machine a person is sitting at. A browser reached over the network has
 * no such thing, so the equivalent is the biggest box the page can offer.
 */
static HtmxResponse *
on_compose(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL, FALSE);
    const gchar *session = htmx_request_get_query_param(request, "session");
    g_autofree gchar *quoted = (session != NULL && session[0] != '\0')
        ? g_uri_escape_string(session, NULL, FALSE) : NULL;
    g_autofree gchar *action = (quoted != NULL)
        ? g_strdup_printf("/a/%s/send?session=%s", escaped, quoted)
        : g_strdup_printf("/a/%s/send", escaped);
    g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
    g_autoptr(HtmxDiv) pad = htmx_div_new();
    g_autoptr(HtmxDiv) card = clawt_web_card("Compose", NULL);
    HtmxElement *body = clawt_web_card_body(card);
    g_autoptr(HtmxForm) form = clawt_web_form(action);
    g_autofree gchar *html = NULL;

    htmx_element_add_class(view, "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");

    clawt_web_add(form, clawt_web_textarea_field("Message", "body", NULL, 20));

    {
        g_autoptr(HtmxDiv) row = htmx_div_new();
        g_autoptr(HtmxButton) send = clawt_web_button("Send", "primary");
        g_autofree gchar *back = (quoted != NULL)
            ? g_strdup_printf("/a/%s/chat?session=%s", escaped, quoted)
            : clawt_web_agent_url(agent_id, CLAWT_PAGE_CHAT);
        g_autoptr(HtmxA) cancel = htmx_a_new_with_href(back);

        htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
        htmx_element_set_attribute(HTMX_ELEMENT(send), "type", "submit");
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(send));

        htmx_element_add_class(HTMX_ELEMENT(cancel), "btn");
        htmx_node_set_text_content(HTMX_NODE(cancel), "Cancel");
        htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(cancel));

        htmx_node_add_child(HTMX_NODE(form), HTMX_NODE(row));
    }

    htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));
    htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(card));
    htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

    html = clawt_web_page(app, agent_id, CLAWT_PAGE_CHAT, view, request);

    return clawt_web_html_response(html);
}



HtmxResponse *
clawt_web_send_message(ClawtWebApp *app, HtmxRequest *request,
                       const gchar *agent_id, const gchar *body)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;

    {
        const gchar *session = posted_session(request);
        g_autofree gchar *sid = session_sid_for(session, agent_id);

        clawt_web_payload_set(payload, "target",
                              sid != NULL ? session : agent_id);
    }
    /* a complete :shortcode: typed and never picked is its emoji (0.83.0) */
    {
        g_autofree gchar *emoji = clawt_emoji_expand(body);

        clawt_web_payload_set(payload, "body", emoji != NULL ? emoji : body);
    }
    clawt_web_payload_set(payload, "from", "user");

    reply = clawt_web_app_call(app, "msg.send",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        return clawt_web_error_page(app, request, agent_id,
                                    CLAWT_PAGE_CHAT,
                                    clawt_web_app_last_error(app));

    {
        const gchar *session = posted_session(request);
        g_autofree gchar *sid = session_sid_for(session, agent_id);
        g_autofree gchar *key = draft_key_for(app, sid != NULL ? session
                                                               : agent_id);

        clawt_draft_store_set(NULL, key, NULL, NULL);
    }

    /*
     * A steer does not enter the transcript until the turn it is
     * steering has ended, so the page has to say where it went. A
     * message that leaves the composer and appears nowhere reads exactly
     * like a message that was lost.
     */
    if (clawt_web_member_bool(clawt_web_root(reply), "steered", FALSE)) {
        g_autofree gchar *note = g_strdup_printf(
            "%s is mid-turn -- held, and sent when this turn ends",
            agent_id);

        return clawt_web_after_action(app, request, agent_id,
                                      CLAWT_PAGE_CHAT, note);
    }

    return clawt_web_after_action(app, request, agent_id,
                                  CLAWT_PAGE_CHAT, NULL);
}

/* Through the daemon, for clawt_web_body_with_files(). */
static JsonNode *
put_through_daemon(const gchar *agent_id,
                   const gchar *name,
                   GBytes      *bytes,
                   gpointer     user_data)
{
    return clawt_web_app_put_attachment(user_data, agent_id, name, bytes);
}

/*
 * What a composer post says: the typed text, trimmed, plus the block
 * naming every file sent with it.
 *
 * Either encoding is read.  The agent composer posts multipart (it has
 * a file input); a room with no one agent to file under posts a plain
 * form, as does anything scripted against the old route.  @with_files
 * says whether any file came, because a message with files is sent as
 * a message even when its text starts with "/" -- running a command
 * and dropping the files would lose what was chosen.
 *
 * Returns: (transfer full) (nullable): the body to send, or %NULL with
 *   @error set
 */
static gchar *
read_composer(ClawtWebApp  *app,
              HtmxRequest  *request,
              const gchar  *file_agent,
              gboolean     *with_files,
              GError      **error)
{
    g_autofree gchar *multipart_body = NULL;
    g_autofree gchar *trimmed = NULL;
    g_autoptr(GPtrArray) files = NULL;
    const gchar *typed;

    *with_files = FALSE;
    files = clawt_web_composer_read(htmx_request_get_content_type(request),
                                    htmx_request_get_body_bytes(request),
                                    &multipart_body, error);

    if (files == NULL)
        return NULL;

    typed = multipart_body != NULL
        ? multipart_body : clawt_web_form_value(request, "body");
    trimmed = g_strdup(typed != NULL ? typed : "");
    g_strstrip(trimmed);

    if (files->len == 0)
        return g_steal_pointer(&trimmed);

    if (file_agent == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "This room has no single agent to keep the files "
                    "for, so nothing was sent.");
        return NULL;
    }

    *with_files = TRUE;

    return clawt_web_body_with_files(file_agent, trimmed, files,
                                     put_through_daemon, app);
}

/*
 * Posting into a group room.
 *
 * `msg.send` resolves a room target the same way it resolves an agent
 * one, so this is the agent path with a different redirect -- a room's
 * page is `/r/<id>`, and sending somebody back to `/a/<room>/chat`
 * would open a conversation with an agent that does not exist.
 */
/*
 * Back to a room's page after acting on it.
 *
 * Its own helper rather than clawt_web_after_action(), which builds an
 * agent URL -- sending somebody to `/a/<room>/chat` opens a
 * conversation with an agent that does not exist.
 *
 * Returns: (transfer full): the redirect
 */
static HtmxResponse *
room_redirect(const gchar *room_id)
{
    g_autofree gchar *escaped = g_uri_escape_string(room_id, NULL, FALSE);
    g_autofree gchar *url = g_strdup_printf("/r/%s", escaped);
    HtmxResponse *response = htmx_response_new();

    htmx_response_set_status(response, 204);
    htmx_response_add_header(response, "HX-Redirect", url);

    return response;
}

static HtmxResponse *
on_room_send(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *room_id = clawt_web_param(params, "id");
    g_autofree gchar *trimmed = NULL;
    g_autofree gchar *file_agent = NULL;
    g_autoptr(ClawtWebPayload) payload = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    gboolean with_files = FALSE;

    /*
     * The agent the room's files go to, asked for now rather than
     * trusted from the page: the room may have gained a second agent
     * since it was drawn, and then there is no right exchange to use.
     */
    if (g_str_has_prefix(htmx_request_get_content_type(request) != NULL
                             ? htmx_request_get_content_type(request) : "",
                         "multipart/form-data")) {
        JsonArray *members = NULL;
        g_autoptr(JsonNode) rooms = room_members(app, room_id, &members);

        file_agent = clawt_web_room_file_agent(members);
    }

    trimmed = read_composer(app, request, file_agent, &with_files, &error);

    if (trimmed == NULL)
        return clawt_web_error_page(app, request, NULL, CLAWT_PAGE_CHAT,
                                    error->message);

    if (*trimmed == '\0')
        return room_redirect(room_id);

    /*
     * A command is run, not posted.
     *
     * Without this every slash command typed in a room went to
     * msg.send: `/help` arrived in the transcript as a message reading
     * "/help", addressed to nobody, and stayed there.  The agent chat
     * has always dispatched them; the room composer is the same box and
     * had no reason to behave differently.
     */
    if (!with_files && trimmed[0] == '/')
        return run_command(app, request, NULL, room_id, trimmed);

    payload = clawt_web_payload_new();
    clawt_web_payload_set(payload, "target", room_id);
    {
        g_autofree gchar *emoji = clawt_emoji_expand(trimmed);

        clawt_web_payload_set(payload, "body", emoji != NULL ? emoji : trimmed);
    }
    clawt_web_payload_set(payload, "from", "user");

    reply = clawt_web_app_call(app, "msg.send",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        return clawt_web_error_page(app, request, NULL, CLAWT_PAGE_CHAT,
                                    clawt_web_app_last_error(app));

    {
        g_autofree gchar *key = draft_key_for(app, room_id);

        clawt_draft_store_set(NULL, key, NULL, NULL);
    }

    return room_redirect(room_id);
}

/*
 * The composer's contents in a room, saved without sending anything --
 * the same debounce and the same store the agent chat uses.
 */
static HtmxResponse *
on_room_draft(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *room_id = clawt_web_param(params, "id");
    const gchar *body = clawt_web_form_value(request, "body");
    g_autofree gchar *key = draft_key_for(app, room_id);

    HtmxResponse *response;

    clawt_draft_store_set(NULL, key,
                          (body != NULL && *body != '\0') ? body : NULL,
                          NULL);

    response = htmx_response_new();
    htmx_response_set_status(response, 204);

    return response;
}

static HtmxResponse *
on_send(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    g_autofree gchar *trimmed = NULL;
    g_autoptr(GError) error = NULL;
    gboolean with_files = FALSE;

    /*
     * The text and any files, in one post: each file is put into the
     * agent's exchange and named in the message by the shared block
     * builder, so the agent is told about it in the same message --
     * a file put there and never mentioned is one it will not open.
     */
    trimmed = read_composer(app, request, agent_id, &with_files, &error);

    if (trimmed == NULL)
        return clawt_web_error_page(app, request, agent_id, CLAWT_PAGE_CHAT,
                                    error->message);

    if (*trimmed == '\0')
        return clawt_web_after_action(app, request, agent_id,
                                      CLAWT_PAGE_CHAT, NULL);

    if (!with_files && trimmed[0] == '/')
        return run_command(app, request, agent_id, NULL, trimmed);

    return clawt_web_send_message(app, request, agent_id, trimmed);
}

static HtmxResponse *
on_transcript_fragment(HtmxRequest *request, GHashTable *params,
                       gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    g_autoptr(HtmxElement) fragment = NULL;
    const gchar *peer = htmx_request_get_query_param(request, "with");
    const gchar *session = htmx_request_get_query_param(request, "session");

    if (peer != NULL && *peer == '\0')
        peer = NULL;

    /*
     * The transcript is re-fetched on every fleet event, so this fires
     * whenever a message arrives for whoever is reading -- which makes
     * it the moment their conversation counts as read.  Without it a
     * reader sitting on a chat would watch its own pill appear in the
     * sidebar and stay: the page render that clears the count only
     * happens on a navigation.
     */
    clawt_web_app_set_viewing_chat(app, agent_id, peer, session);

    fragment = transcript(app, agent_id, FALSE, FALSE, peer, session);

    return clawt_web_fragment_response(fragment);
}

/*
 * The same for a room, which is its own selection.  Served by the agent's
 * handler, a room was recorded as an agent called that: its row lost the
 * selection at the first refresh, and its messages counted as unread
 * while it was on screen (VENTURE #1002).
 */
static HtmxResponse *
on_room_transcript_fragment(HtmxRequest *request, GHashTable *params,
                            gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *room_id = clawt_web_param(params, "id");
    g_autoptr(HtmxElement) fragment = NULL;

    (void)request;

    clawt_web_app_set_viewing_room(app, room_id);
    fragment = transcript(app, room_id, TRUE, FALSE, NULL, NULL);

    return clawt_web_fragment_response(fragment);
}

/*
 * Just the live step region, for the sse:step trigger.
 *
 * Deliberately not the whole transcript: this fires tens of times per
 * turn, and re-rendering a conversation each time is what the separate
 * trigger exists to avoid.
 */
static HtmxResponse *
on_steps_fragment(HtmxRequest *request, GHashTable *params,
                  gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    g_autoptr(HtmxElement) fragment = NULL;
    const gchar *peer = htmx_request_get_query_param(request, "with");

    if (peer != NULL && *peer == '\0')
        peer = NULL;

    fragment = turn_steps(app, agent_id, peer,
                          htmx_request_get_query_param(request, "session"));

    return clawt_web_fragment_response(fragment);
}

/*
 * The bytes of one attachment.
 *
 * Fetched from the daemon rather than read off disk: clawtilla-web and
 * clawtillad need not be the same process or the same machine, and this
 * is the whole reason the daemon copies an agent's file at send time
 * instead of passing the path along.
 */
static HtmxResponse *
on_attachment(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *id = clawt_web_param(params, "id");
    g_autofree gchar *sent_name = NULL;
    g_autoptr(GBytes) bytes = NULL;
    HtmxResponse *response;
    const gchar *name;

    (void)request;

    if (id == NULL)
        return htmx_response_not_found();

    bytes = clawt_web_app_get_attachment(app, id, &sent_name);

    if (bytes == NULL)
        return htmx_response_not_found();

    name = sent_name != NULL ? sent_name : "file";

    response = htmx_response_new();
    htmx_response_set_bytes(response, bytes);

    /*
     * The type from the name, and `application/octet-stream` when it is
     * not one we recognise.  Guessing from the bytes would mean sniffing
     * content a model produced, which is how a browser is talked into
     * rendering something as HTML.
     */
    htmx_response_set_content_type(
        response, image_type(name) != NULL ? image_type(name)
                                           : "application/octet-stream");

    /*
     * An attachment is content this server did not write, so it is served
     * with the browser told not to make anything of it.
     *
     * `nosniff` pins the type above.  The sandbox is for SVG, which is
     * the one entry on the image list that is also a *document*: an
     * `<img src>` never runs its script, but "open image in new tab" --
     * a routine thing to do with a screenshot -- makes it a top-level
     * page in this origin, and this origin is a fleet with no login on
     * it.  An empty `sandbox` gives it an opaque origin and no scripting
     * while leaving it renderable, which serving it as a download would
     * not.
     */
    htmx_response_add_header(response, "X-Content-Type-Options", "nosniff");
    htmx_response_add_header(response, "Content-Security-Policy",
                             "sandbox; default-src 'none'; style-src "
                             "'unsafe-inline'; img-src data:");

    /*
     * Never inline for anything that is not an image.  A file an agent
     * produced is content this server did not write, and letting a
     * browser render it in this origin is how a transcript becomes a
     * script.
     */
    if (image_type(name) == NULL) {
        g_autofree gchar *disposition = g_strdup_printf(
            "attachment; filename=\"%s\"", name);

        htmx_response_add_header(response, "Content-Disposition",
                                 disposition);
    }

    return response;
}

/* ── A conversation's files ──────────────────────────────────────── */

/*
 * A text file's first lines for each text tile, asked of the daemon.
 *
 * Capped, because each is a request made while the page renders: a
 * conversation with hundreds of logs would otherwise hold the page for
 * hundreds of round trips.  The rest show as a "text" label.
 */
#define GALLERY_TEXT_TILES (24)

static GHashTable *
gallery_texts(ClawtWebApp *app, JsonArray *items)
{
    GHashTable *texts = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, g_free);
    guint asked = 0;
    guint i;

    for (i = 0; items != NULL && i < json_array_get_length(items) &&
                asked < GALLERY_TEXT_TILES; i++) {
        JsonObject *item = json_array_get_object_element(items, i);
        const gchar *id = clawt_web_member(item, "id", NULL);
        g_autoptr(ClawtWebPayload) payload = NULL;
        g_autoptr(JsonNode) reply = NULL;
        const gchar *text;

        if (id == NULL ||
            g_strcmp0(clawt_web_member(item, "kind", ""), "text") != 0 ||
            !clawt_web_member_bool(item, "exists", FALSE) ||
            g_hash_table_contains(texts, id))
            continue;

        asked++;
        payload = clawt_web_payload_new();
        clawt_web_payload_set(payload, "id", id);
        reply = clawt_web_app_call(app, "attachment.thumbnail",
                                   clawt_web_payload_take(
                                       g_steal_pointer(&payload)));
        text = clawt_web_member(clawt_web_root(reply), "text", NULL);

        if (text != NULL)
            g_hash_table_insert(texts, g_strdup(id), g_strdup(text));
    }

    return texts;
}

/*
 * The Files page for one conversation: attachment.list's items as a
 * grid.  @member is "agent" or "room", the key attachment.list takes.
 *
 * Returns: (transfer full): the view
 */
static HtmxElement *
gallery_view(ClawtWebApp *app, const gchar *member, const gchar *target,
             const gchar *back)
{
    g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
    g_autoptr(HtmxDiv) pad = htmx_div_new();
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GHashTable) texts = NULL;
    JsonArray *items;

    htmx_element_add_class(view, "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");
    clawt_web_add(pad, clawt_web_section_title("Files in this conversation"));

    {
        g_autoptr(HtmxA) link = htmx_a_new_with_href(back);

        htmx_element_add_class(HTMX_ELEMENT(link), "btn");
        htmx_node_set_text_content(HTMX_NODE(link), "\xe2\x86\x90 Chat");
        htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(link));
    }

    clawt_web_payload_set(payload, member, target);
    reply = clawt_web_app_call(app, "attachment.list",
                               clawt_web_payload_take(
                                   g_steal_pointer(&payload)));

    if (reply == NULL) {
        clawt_web_add(pad, clawt_web_notice(clawt_web_app_last_error(app),
                                            "error"));
    } else {
        items = clawt_web_member_array(clawt_web_root(reply), "items");
        texts = gallery_texts(app, items);
        clawt_web_add(pad, clawt_web_files_grid(items, texts));
    }

    htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

    return g_steal_pointer(&view);
}

static HtmxResponse *
on_agent_gallery(HtmxRequest *request, GHashTable *params,
                 gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    g_autofree gchar *escaped = g_uri_escape_string(agent_id, NULL, FALSE);
    g_autofree gchar *back = g_strdup_printf("/a/%s/chat", escaped);
    g_autoptr(HtmxElement) view = gallery_view(app, "agent", agent_id, back);
    g_autofree gchar *html = clawt_web_page(app, agent_id, CLAWT_PAGE_CHAT,
                                            view, request);

    return clawt_web_html_response(html);
}

static HtmxResponse *
on_room_gallery(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *room_id = clawt_web_param(params, "id");
    g_autofree gchar *escaped = g_uri_escape_string(room_id, NULL, FALSE);
    g_autofree gchar *back = g_strdup_printf("/r/%s", escaped);
    g_autoptr(HtmxElement) view = gallery_view(app, "room", room_id, back);
    g_autofree gchar *html = clawt_web_shell_page(app, "Files", view,
                                                  request);

    return clawt_web_html_response(html);
}

/*
 * A PDF's first page, as the PNG attachment.thumbnail draws.
 *
 * Served with the headers /f/attachment/<id> uses, though the bytes are
 * a PNG the daemon wrote rather than the file itself: the type is pinned
 * and the page that would open it sandboxed.  Anything the daemon will
 * not draw -- an image, a text file, an unknown or hostile id, a build
 * without poppler -- is a 404, and the tile's <img> shows its alt text.
 */
static HtmxResponse *
on_attachment_thumb(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *id = clawt_web_param(params, "id");
    const gchar *size = htmx_request_get_query_param(request, "size");
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GBytes) bytes = NULL;
    HtmxResponse *response;
    const gchar *encoded;
    guchar *raw;
    gsize length = 0;

    clawt_web_payload_set(payload, "id", id);

    if (size != NULL)
        clawt_web_payload_set_int(
            payload, "size",
            (gint64)clawt_attachment_thumbnail_size(
                g_ascii_strtoll(size, NULL, 10)));

    reply = clawt_web_app_call(app, "attachment.thumbnail",
                               clawt_web_payload_take(
                                   g_steal_pointer(&payload)));
    encoded = clawt_web_member(clawt_web_root(reply), "base64", NULL);

    if (encoded == NULL)
        return htmx_response_not_found();

    raw = g_base64_decode(encoded, &length);
    bytes = g_bytes_new_take(raw, length);

    response = htmx_response_new();
    htmx_response_set_bytes(response, bytes);
    htmx_response_set_content_type(response, "image/png");
    htmx_response_add_header(response, "X-Content-Type-Options", "nosniff");
    htmx_response_add_header(response, "Content-Security-Policy",
                             "sandbox; default-src 'none'");

    /* Ids name immutable bytes, so its picture never changes either. */
    htmx_response_add_header(response, "Cache-Control",
                             "private, max-age=86400");

    return response;
}

/*
 * Kills the CLI carrying out this agent's turn, and leaves the agent up.
 *
 * Deliberately not `agent.stop`, which takes the agent down along with
 * its container or VM and needs a start afterwards. What somebody
 * watching an agent go the wrong way wants is for the work to end and
 * the conversation to stay where it is.
 */
HtmxResponse *
clawt_web_chat_interrupt(ClawtWebApp *app, HtmxRequest *request,
                         const gchar *agent_id)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *said = NULL;
    gint64 killed;

    clawt_web_payload_set(payload, "agent", agent_id);

    reply = clawt_web_app_call(app, "agent.interrupt",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    if (reply == NULL)
        return clawt_web_error_page(app, request, agent_id,
                                    CLAWT_PAGE_CHAT,
                                    clawt_web_app_last_error(app));

    /*
     * The count is the answer. "Stopped" over an agent that was between
     * turns claims something happened that did not, and the next thing
     * it says would then read as it ignoring the button.
     */
    killed = clawt_web_member_int(clawt_web_root(reply), "killed", 0);

    said = (killed > 0)
           ? g_strdup_printf("Stopped: %" G_GINT64_FORMAT
                             " process(es) ended.", killed)
           : g_strdup("It was between turns -- nothing was running to stop.");

    return clawt_web_after_action(app, request, agent_id,
                                  CLAWT_PAGE_CHAT, said);
}

static HtmxResponse *
on_interrupt(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");

    return clawt_web_chat_interrupt(app, request, agent_id);
}

/*
 * The composer's contents, saved without sending anything.
 *
 * Answers 204 rather than a page: this fires while somebody is typing,
 * and re-rendering the composer under the cursor would take the rest of
 * the sentence with it.
 */
static HtmxResponse *
on_draft(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *body = clawt_web_form_value(request, "body");
    g_autofree gchar *key = NULL;
    HtmxResponse *response;

    if (agent_id != NULL) {
        const gchar *session = posted_session(request);
        g_autofree gchar *sid = session_sid_for(session, agent_id);

        key = draft_key_for(app, sid != NULL ? session : agent_id);
        clawt_draft_store_set(NULL, key, body, NULL);
    }

    response = htmx_response_new();
    htmx_response_set_status(response, 204);

    return response;
}

/* ── The exchange between two agents ───────────────────────────── */

/*
 * What clawt_chat_exchange() keeps of the direct room between the two,
 * read as the conversation switcher reads it -- the daemon resolves the
 * room from a member and a viewer -- with a longer reach back.
 */
static JsonArray *
exchange_for(ClawtWebApp *app, const gchar *agent_id, const gchar *peer_id)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;

    clawt_web_payload_set(payload, "room", peer_id);
    clawt_web_payload_set(payload, "as", agent_id);
    clawt_web_payload_set_int(payload, "limit", 500);

    reply = clawt_web_app_call(app, "room.history",
                               clawt_web_payload_take(
                                   g_steal_pointer(&payload)));

    return clawt_chat_exchange(
        clawt_web_member_array(clawt_web_root(reply), "messages"),
        agent_id, peer_id);
}

/* The side panel's list, for the htmx request "View exchange" makes. */
static HtmxResponse *
on_exchange_fragment(HtmxRequest *request, GHashTable *params,
                     gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *peer = htmx_request_get_query_param(request, "with");
    g_autoptr(JsonArray) exchange = NULL;
    g_autoptr(HtmxElement) element = NULL;

    if (peer == NULL || *peer == '\0')
        return clawt_web_fragment_response(HTMX_ELEMENT(clawt_web_text(
            "Which agent's requests? The link names none.", "muted")));

    exchange = exchange_for(app, agent_id, peer);
    element = clawt_web_exchange_element(exchange, agent_id, peer, TRUE);

    return clawt_web_fragment_response(element);
}

/*
 * The same list as a page of its own: what the link opens with
 * scripting off, and what a bookmark of it opens.
 */
static HtmxResponse *
on_exchange_page(HtmxRequest *request, GHashTable *params,
                 gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *peer = htmx_request_get_query_param(request, "with");
    g_autoptr(JsonArray) exchange = NULL;
    g_autoptr(HtmxElement) main_el = HTMX_ELEMENT(htmx_main_new());
    g_autofree gchar *html = NULL;

    if (peer == NULL || *peer == '\0')
        return clawt_web_error_page(app, request, agent_id, CLAWT_PAGE_CHAT,
                                    "Which agent's requests? The link "
                                    "names none.");

    exchange = exchange_for(app, agent_id, peer);
    htmx_element_add_class(main_el, "chat");
    clawt_web_add(main_el, clawt_web_exchange_element(exchange, agent_id,
                                                      peer, FALSE));
    html = clawt_web_page(app, agent_id, CLAWT_PAGE_CHAT, main_el, request);

    return clawt_web_html_response(html);
}

/* What connector.app_get says about one app, or NULL with the error kept. */
static JsonNode *
fetch_app(ClawtWebApp *app, const gchar *agent_id, const gchar *app_id,
          gchar **failure)
{
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    JsonNode *reply;

    clawt_web_payload_set(payload, "agent", agent_id);
    clawt_web_payload_set(payload, "app", app_id);

    reply = clawt_web_app_call(app, "connector.app_get",
                               clawt_web_payload_take(g_steal_pointer(&payload)));

    /* Copied at once: the next call frees the borrowed string. */
    if (reply == NULL)
        *failure = g_strdup(clawt_web_app_last_error(app));

    return reply;
}

/*
 * An opened app, into its card: fetched only now, when somebody pressed
 * Open -- never at page load.
 */
static HtmxResponse *
on_app_frame(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    g_autofree gchar *app_id = clawt_web_param(params, "app");
    g_autofree gchar *failure = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) element = NULL;

    (void)request;

    reply = fetch_app(app, agent_id, app_id, &failure);

    if (reply == NULL)
        element = HTMX_ELEMENT(clawt_web_text(
            failure != NULL ? failure : "That app could not be opened.",
            "muted"));
    else
        element = clawt_web_app_frame(clawt_web_root(reply));

    return clawt_web_fragment_response(element);
}

/*
 * The same app on a page of its own: what GTK and lrg open, since they
 * cannot draw HTML, and what a bookmark of it opens.
 */
static HtmxResponse *
on_app_page(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    g_autofree gchar *app_id = clawt_web_param(params, "app");
    g_autofree gchar *failure = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(HtmxElement) main_el = HTMX_ELEMENT(htmx_main_new());
    g_autofree gchar *html = NULL;
    JsonObject *root;
    const gchar *title;

    reply = fetch_app(app, agent_id, app_id, &failure);

    if (reply == NULL)
        return clawt_web_error_page(app, request, agent_id, CLAWT_PAGE_CHAT,
                                    failure != NULL
                                        ? failure
                                        : "That app could not be opened.");

    root = clawt_web_root(reply);
    title = json_object_get_string_member_with_default(root, "title", NULL);

    htmx_element_add_class(main_el, "chat");
    clawt_web_add(main_el, clawt_web_text(
        title != NULL ? title
            : json_object_get_string_member_with_default(root, "tool", "App"),
        "app-title"));
    clawt_web_add(main_el, clawt_web_app_frame(root));
    html = clawt_web_page(app, agent_id, CLAWT_PAGE_CHAT, main_el, request);

    return clawt_web_html_response(html);
}

/* A JSON-RPC answer for an app's view.  Always 200: the view reads it. */
static HtmxResponse *
app_call_response(const gchar *answer)
{
    HtmxResponse *response = htmx_response_new_with_content(answer);

    htmx_response_set_content_type(response, "application/json");
    htmx_response_add_header(response, "Cache-Control", "no-store");

    return response;
}

/* @data is the view's own JSON-RPC id, or %NULL when it sent none. */
static HtmxResponse *
app_call_answered(ClawtWebApp *app, HtmxRequest *request, JsonNode *reply,
                  const GError *error, gpointer data)
{
    JsonObject *root = clawt_web_root(reply);
    g_autofree gchar *answer = NULL;

    (void)app;
    (void)request;

    if (root != NULL && json_object_has_member(root, "result") &&
        JSON_NODE_HOLDS_OBJECT(json_object_get_member(root, "result")))
        answer = clawt_web_app_bridge_response(
            data, json_object_get_object_member(root, "result"), NULL);
    else
        answer = clawt_web_app_bridge_response(
            data, NULL,
            error != NULL ? error->message : "the daemon did not answer");

    return app_call_response(answer);
}

/*
 * An app's own tools/call, forwarded by the page's bridge.  The body is
 * the view's message as it posted it; the answer is the JSON-RPC
 * response the bridge posts back.  Always 200 with JSON: a refusal is a
 * JSON-RPC error the view can read, not a page.
 */
static HtmxResponse *
on_app_call(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    g_autofree gchar *app_id = clawt_web_param(params, "app");
    g_autofree gchar *tool = NULL;
    g_autofree gchar *refusal = NULL;
    g_autoptr(JsonNode) arguments = NULL;
    g_autoptr(JsonNode) id = NULL;
    g_autoptr(JsonBuilder) builder = NULL;

    if (!clawt_web_app_bridge_parse(htmx_request_get_body(request), &tool,
                                    &arguments, &id, &refusal))
        return app_call_response(refusal);

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder, agent_id);
    json_builder_set_member_name(builder, "app");
    json_builder_add_string_value(builder, app_id);
    json_builder_set_member_name(builder, "tool");
    json_builder_add_string_value(builder, tool);

    if (arguments != NULL) {
        json_builder_set_member_name(builder, "arguments");
        json_builder_add_value(builder, json_node_copy(arguments));
    }

    json_builder_end_object(builder);

    /*
     * Longer than the daemon's own limit on the call, so the daemon's
     * sentence arrives rather than this client's timeout.  And deferred:
     * the call may be waiting on a person's approval.
     */
    return clawt_web_app_call_deferred(
        app, request, "connector.app_call", json_builder_get_root(builder),
        CLAWT_MCP_APP_CALL_TIMEOUT_SECONDS + 30, app_call_answered,
        g_steal_pointer(&id), (GDestroyNotify)json_node_unref);
}

/* The web app manifest; see clawt_web_manifest_json(). */
static HtmxResponse *
on_manifest(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    (void)request;
    (void)params;
    (void)user_data;

    return clawt_web_manifest_response();
}

/*
 * The session bar. urlencoded, so the fields are form values, unlike
 * the multipart composer.
 */
static HtmxResponse *
on_session(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *op = clawt_web_form_value(request, "op");
    const gchar *sid = clawt_web_form_value(request, "sid");
    const gchar *name = clawt_web_form_value(request, "name");
    const gchar *session = clawt_web_form_value(request, "session");
    const gchar *kind = NULL;
    gboolean confirm = FALSE;

    if (sid != NULL && sid[0] == '\0')
        sid = NULL;

    if (name != NULL && name[0] == '\0')
        name = NULL;

    /* Fork from here (VENTURE #152): opens the new session. */
    if (g_strcmp0(op, "fork") == 0) {
        g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
        g_autoptr(JsonNode) reply = NULL;

        clawt_web_payload_set(payload, "room",
                              clawt_web_form_value(request, "room"));
        clawt_web_payload_set(payload, "message_id",
                              clawt_web_form_value(request, "message_id"));
        clawt_web_payload_set(payload, "name", name);
        reply = clawt_web_app_call(app, "session.fork",
                                   clawt_web_payload_take(
                                       g_steal_pointer(&payload)));

        if (reply == NULL)
            return clawt_web_error_page(app, request, agent_id,
                                        CLAWT_PAGE_CHAT,
                                        clawt_web_app_last_error(app));

        return chat_hx_redirect(agent_id,
                                clawt_web_member(clawt_web_root(reply),
                                                 "room", NULL));
    }

    if (g_strcmp0(op, "new") == 0)
        kind = "session.new";
    else if (g_strcmp0(op, "rename") == 0)
        kind = "session.rename";
    else if (g_strcmp0(op, "archive") == 0)
        kind = "session.archive";
    else if (g_strcmp0(op, "delete") == 0) {
        kind = "session.delete";
        /* the daemon refuses one without it, and says what it destroys */
        confirm = clawt_web_form_flag(request, "confirm");
    } else {
        return clawt_web_error_page(app, request, agent_id, CLAWT_PAGE_CHAT,
                                    "which session action?");
    }

    return session_call(app, request, agent_id, kind, sid, name, confirm,
                        g_strcmp0(op, "rename") == 0 ? session : NULL);
}

/*
 * The session switcher, on its own, for sse:session.
 *
 * The transcript listens for fleet and does not contain this bar, so a
 * rename or a delete from another client would leave the tabs as they
 * were.  A session query that session.list no longer has was deleted:
 * HX-Redirect navigates to the agent's main dm instead of swapping a
 * page into the bar.  A list that failed, or never answered, is not
 * that: found would stay false and every open session page would be
 * sent to the main room.  The switcher is returned as it is.
 */
static HtmxResponse *
on_session_fragment(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
    ClawtWebApp *app = user_data;
    g_autofree gchar *agent_id = clawt_web_param(params, "id");
    const gchar *session = htmx_request_get_query_param(request, "session");
    g_autoptr(ClawtWebPayload) payload = NULL;
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *sessions;
    gboolean found = FALSE;
    guint i;

    if (session != NULL && session[0] == '\0')
        session = NULL;

    if (session != NULL) {
        payload = clawt_web_payload_new();
        clawt_web_payload_set(payload, "agent", agent_id);
        reply = clawt_web_app_call(
            app, "session.list",
            clawt_web_payload_take(g_steal_pointer(&payload)));

        /*
         * NULL is no reply.  An error frame is the daemon refusing the
         * list.  Neither one means the session on screen was deleted.
         */
        if (reply != NULL && !clawt_ipc_frame_is_error(reply)) {
            sessions = clawt_web_member_array(clawt_web_root(reply),
                                             "sessions");

            for (i = 0; sessions != NULL &&
                 i < json_array_get_length(sessions); i++) {
                JsonObject *one = json_array_get_object_element(sessions, i);

                if (g_strcmp0(clawt_web_member(one, "room", ""),
                              session) == 0)
                    found = TRUE;
            }

            if (!found) {
                g_autofree gchar *escaped = g_uri_escape_string(agent_id,
                                                               NULL, FALSE);
                g_autofree gchar *location = g_strdup_printf("/a/%s/chat",
                                                             escaped);

                return clawt_web_redirect(request, location);
            }
        }
    }

    {
        g_autoptr(HtmxElement) fragment = session_switcher(app, agent_id,
                                                          session);

        return clawt_web_fragment_response(fragment);
    }
}

/* GET /f/emoji?q=jo (0.83.0): the composer's `:` completion rows. */
static HtmxResponse *
on_emoji_fragment(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    const gchar *q = htmx_request_get_query_param(request, "q");
    g_autoptr(HtmxElement) rows = clawt_web_emoji_rows(q);
    g_autofree gchar *html = htmx_element_render(rows);
    HtmxResponse *response = htmx_response_new();

    (void)params;
    (void)user_data;
    htmx_response_set_content(response, html);
    return response;
}

/*
 * POST /react (0.83.0): room, message_id, op (add or remove) and either
 * emoji (a chip or a quick button) or emoji_text (the :shortcode: field).
 * htmx gets 204 -- the stream redraws the transcript -- or, for one that
 * was refused, 422, which leaves the picker open with what was typed in
 * it; a plain post goes back where it came from.
 */
static HtmxResponse *
on_react(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    ClawtWebApp *app = user_data;
    const gchar *room = clawt_web_form_value(request, "room");
    const gchar *message_id = clawt_web_form_value(request, "message_id");
    const gchar *emoji = clawt_web_form_value(request, "emoji");
    const gchar *typed = clawt_web_form_value(request, "emoji_text");
    gboolean remove = g_strcmp0(clawt_web_form_value(request, "op"),
                                "remove") == 0;
    g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
    g_autoptr(JsonNode) reply = NULL;
    HtmxResponse *response;

    (void)params;

    if (typed != NULL && *typed != '\0')
        emoji = typed;

    if (room != NULL && message_id != NULL && emoji != NULL && *emoji != '\0') {
        clawt_web_payload_set(payload, "room", room);
        clawt_web_payload_set(payload, "message", message_id);
        clawt_web_payload_set(payload, "emoji", emoji);
        reply = clawt_web_app_call(app, remove ? "message.unreact"
                                               : "message.react",
                                   clawt_web_payload_take(g_steal_pointer(&payload)));
        if (reply == NULL)
            g_message("web: reaction refused: %s", clawt_web_app_last_error(app));
    }

    if (!htmx_request_is_htmx(request)) {
        const gchar *back = clawt_web_form_value(request, "back");

        return clawt_web_redirect(request, back != NULL && back[0] == '/'
                                               ? back : "/");
    }

    response = htmx_response_new();
    htmx_response_set_status(response, reply != NULL ? 204 : 422);
    return response;
}

void
clawt_web_register_chat(HtmxRouter *router, ClawtWebApp *app)
{
    htmx_router_post(router, "/a/:id/send", on_send, app);
    htmx_router_post(router, "/a/:id/session", on_session, app);
    htmx_router_post(router, "/r/:id/send", on_room_send, app);
    htmx_router_post(router, "/r/:id/draft", on_room_draft, app);
    htmx_router_post(router, "/a/:id/draft", on_draft, app);
    htmx_router_post(router, "/a/:id/interrupt", on_interrupt, app);
    htmx_router_post(router, "/react", on_react, app);
    htmx_router_get(router, "/f/emoji", on_emoji_fragment, app);
    htmx_router_get(router, "/f/a/:id/transcript", on_transcript_fragment, app);
    htmx_router_get(router, "/f/r/:id/transcript", on_room_transcript_fragment,
                    app);
    htmx_router_get(router, "/f/a/:id/sessions", on_session_fragment, app);
    htmx_router_get(router, "/f/a/:id/steps", on_steps_fragment, app);
    htmx_router_get(router, "/f/attachment/:id", on_attachment, app);
    htmx_router_get(router, "/f/attachment/:id/thumb", on_attachment_thumb,
                    app);
    htmx_router_get(router, "/a/:id/attachments", on_agent_gallery, app);
    htmx_router_get(router, "/r/:id/attachments", on_room_gallery, app);
    htmx_router_get(router, "/a/:id/export", on_export, app);
    htmx_router_get(router, "/a/:id/copy", on_copy, app);
    htmx_router_get(router, "/a/:id/compose", on_compose, app);

    /* before clawt_web_register_views(), whose /a/:id/:view takes all */
    htmx_router_get(router, "/a/:id/exchange", on_exchange_page, app);
    htmx_router_get(router, "/f/a/:id/exchange", on_exchange_fragment, app);
    htmx_router_get(router, "/a/:id/app/:app/frame", on_app_frame, app);
    htmx_router_post(router, "/a/:id/app/:app/call", on_app_call, app);
    htmx_router_get(router, "/a/:id/app/:app", on_app_page, app);
    htmx_router_get(router, CLAWT_WEB_MANIFEST_PATH, on_manifest, app);
}
