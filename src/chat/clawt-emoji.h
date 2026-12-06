/*
 * clawt-emoji.h - Emoji for the daemon and every client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * One table for all of it -- libreclaw's LcEmoji, generated from
 * Unicode's emoji-test.txt and GitHub's gemoji (see
 * deps/libreclaw/data/emoji/PROVENANCE.org) -- so the daemon's
 * emoji-only rule, a reaction's key and each client's ":jo" completion
 * agree on what an emoji is and what it is called.  These are the few
 * things clawtilla asks of it, in clawtilla's words.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include <libreclaw.h>

G_BEGIN_DECLS

/**
 * CLAWT_EMOJI_COMPLETE_MIN:
 *
 * How many characters after a `:` open the emoji completion: ":jo"
 * does, ":j" does not, so typing a time or a colon in prose stays quiet.
 *
 * Since: 0.83.0
 */
#define CLAWT_EMOJI_COMPLETE_MIN (2)

/**
 * CLAWT_EMOJI_COMPLETE_MAX:
 *
 * The most emoji a completion list offers.
 *
 * Since: 0.83.0
 */
#define CLAWT_EMOJI_COMPLETE_MAX (12)

/**
 * clawt_emoji_is_reaction:
 * @text: (nullable): an agent's whole reply
 *
 * Whether @text is one to %LC_EMOJI_REACTION_MAX emoji and nothing else
 * (whitespace aside; a complete `:shortcode:` counts as its emoji).  A
 * ZWJ family, a skin tone, a flag or a keycap is one emoji.
 *
 * Returns: %TRUE when the reply is a reaction
 *
 * Since: 0.83.0
 */
gboolean clawt_emoji_is_reaction(const gchar *text);

/**
 * clawt_emoji_split_reaction:
 * @text: (nullable): a reply clawt_emoji_is_reaction() accepts
 *
 * The reactions @text stands for, one per distinct emoji, each in its
 * fully-qualified form.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): the
 *   emoji, or %NULL when @text is not a reaction
 *
 * Since: 0.83.0
 */
gchar **clawt_emoji_split_reaction(const gchar *text);

/**
 * clawt_emoji_reaction_key:
 * @text: (nullable): what was given as a reaction: one emoji, or a
 *   shortcode with or without colons
 *
 * The form a reaction is stored and compared in, so ":+1:", "+1", "👍"
 * and "👍" with a VS16 are one reaction.
 *
 * Returns: (transfer full) (nullable): the emoji, or %NULL when @text is
 *   not exactly one
 *
 * Since: 0.83.0
 */
gchar *clawt_emoji_reaction_key(const gchar *text);

/**
 * clawt_emoji_expand:
 * @text: (nullable): a message being sent
 *
 * Replaces each complete, known `:shortcode:` with its emoji; an
 * unknown `:word:`, and anything inside a code span or fence, is left
 * as typed.  Clients call it on send.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL for %NULL
 *
 * Since: 0.83.0
 */
gchar *clawt_emoji_expand(const gchar *text);

/**
 * clawt_emoji_describe:
 * @glyphs: (nullable): one or more emoji
 *
 * Their names: "thumbs up", "thumbs up, party popper".
 *
 * Returns: (transfer full) (nullable): the names, or %NULL when @glyphs
 *   is not only emoji
 *
 * Since: 0.83.0
 */
gchar *clawt_emoji_describe(const gchar *glyphs);

/**
 * clawt_emoji_prefix_at:
 * @body: (nullable): what has been typed into a composer
 * @offset: where the cursor is, in bytes from the start of @body
 * @start: (out) (optional): where the `:` is, in bytes
 *
 * The `:shortcode` being typed at @offset, without its colon, when it
 * is long enough to complete (%CLAWT_EMOJI_COMPLETE_MIN characters), or
 * %NULL.  The colon must start a word -- the start of @body or after
 * whitespace or an opening bracket -- so "12:30", "http://" and
 * "key:value" never open the list.  The characters after it must be
 * shortcode characters (letters, digits, `_`, `+`, `-`).
 *
 * The clients' `:` completion asks here, as their `@` completion asks
 * clawt_mention_prefix_at(), so all three open on the same keystrokes.
 *
 * Returns: (transfer full) (nullable): the partial shortcode, or %NULL
 *
 * Since: 0.83.0
 */
gchar *clawt_emoji_prefix_at(const gchar *body,
                             gsize        offset,
                             gsize       *start);

/**
 * clawt_emoji_complete:
 * @prefix: what was typed after the `:`
 * @max: the most to return; 0 for %CLAWT_EMOJI_COMPLETE_MAX
 *
 * The emoji a completion list offers: exact shortcode first, then
 * shortcodes starting with @prefix, then names with a word starting
 * with it (lc_emoji_search()).
 *
 * Returns: (transfer container) (element-type LcEmojiInfo): the choices
 *
 * Since: 0.83.0
 */
GPtrArray *clawt_emoji_complete(const gchar *prefix,
                                guint        max);

/**
 * clawt_emoji_choice_label:
 * @info: an emoji
 *
 * How a completion row or a picker tooltip shows it:
 * "👍  :+1:  thumbs up" (the glyph, its first shortcode when it has
 * one, and its name).
 *
 * Returns: (transfer full): the label
 *
 * Since: 0.83.0
 */
gchar *clawt_emoji_choice_label(const LcEmojiInfo *info);

/**
 * clawt_emoji_insert:
 * @body: the composer's text
 * @start: where the `:` is (from clawt_emoji_prefix_at())
 * @offset: the cursor
 * @glyph: the chosen emoji
 * @cursor: (out) (optional): where the cursor goes, after the emoji
 *
 * @body with the `:partial` between @start and @offset replaced by
 * @glyph.  What choosing a completion row does, in every client.
 *
 * Returns: (transfer full): the new text
 *
 * Since: 0.83.0
 */
gchar *clawt_emoji_insert(const gchar *body,
                          gsize        start,
                          gsize        offset,
                          const gchar *glyph,
                          gsize       *cursor);

G_END_DECLS
