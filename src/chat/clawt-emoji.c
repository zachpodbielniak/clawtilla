/*
 * clawt-emoji.c - Emoji for the daemon and every client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Thin by design: what an emoji is lives in libreclaw (LcEmoji), so the
 * daemon and an agent's own libreclaw never disagree.  What is here is
 * clawtilla's part -- the composer rules for when `:` completion opens
 * and what choosing a row does -- kept in the library so gtk, lrg and
 * the web client cannot drift apart.
 */

#include "clawtilla.h"

#include <string.h>

gboolean
clawt_emoji_is_reaction(const gchar *text)
{
	return lc_emoji_is_reaction(text);
}

gchar **
clawt_emoji_split_reaction(const gchar *text)
{
	return lc_emoji_split_reaction(text);
}

gchar *
clawt_emoji_reaction_key(const gchar *text)
{
	return lc_emoji_reaction_key(text);
}

gchar *
clawt_emoji_expand(const gchar *text)
{
	return lc_emoji_expand_shortcodes(text);
}

gchar *
clawt_emoji_describe(const gchar *glyphs)
{
	return lc_emoji_describe(glyphs);
}

/* A character a shortcode may contain. */
static gboolean
is_code_char(gchar c)
{
	return g_ascii_isalnum(c) || c == '_' || c == '+' || c == '-';
}

gchar *
clawt_emoji_prefix_at(
	const gchar *body,
	gsize        offset,
	gsize       *start
){
	gsize len;
	gsize i;

	if (body == NULL)
		return NULL;
	len = strlen(body);
	if (offset > len)
		return NULL;

	/* 1. Back from the cursor over shortcode characters to the colon. */
	i = offset;
	while (i > 0 && is_code_char(body[i - 1]))
		i--;
	if (i == 0 || body[i - 1] != ':')
		return NULL;

	/* 2. Long enough to be worth a list. */
	if (offset - i < CLAWT_EMOJI_COMPLETE_MIN)
		return NULL;

	/* 3. The colon starts a word: nothing, whitespace or an opener
	 *    before it -- not "12:30", "http:", "key:" or "::". */
	if (i >= 2) {
		gchar before = body[i - 2];

		if (!g_ascii_isspace(before) && before != '(' && before != '[' &&
		    before != '{' && before != '"' && before != '\'')
			return NULL;
	}

	if (start != NULL)
		*start = i - 1;
	return g_strndup(body + i, offset - i);
}

GPtrArray *
clawt_emoji_complete(
	const gchar *prefix,
	guint        max
){
	return lc_emoji_search(prefix, max > 0 ? max : CLAWT_EMOJI_COMPLETE_MAX);
}

gchar *
clawt_emoji_choice_label(const LcEmojiInfo *info)
{
	g_autofree gchar *code = NULL;

	g_return_val_if_fail(info != NULL, NULL);

	code = lc_emoji_info_dup_shortcode(info);
	if (code != NULL)
		return g_strdup_printf("%s  :%s:  %s", lc_emoji_info_get_glyph(info),
		                       code, lc_emoji_info_get_name(info));
	return g_strdup_printf("%s  %s", lc_emoji_info_get_glyph(info),
	                       lc_emoji_info_get_name(info));
}

gchar *
clawt_emoji_insert(
	const gchar *body,
	gsize        start,
	gsize        offset,
	const gchar *glyph,
	gsize       *cursor
){
	GString *out;
	gsize len;

	g_return_val_if_fail(body != NULL, NULL);
	g_return_val_if_fail(glyph != NULL, NULL);

	len = strlen(body);
	offset = MIN(offset, len);
	start = MIN(start, offset);

	out = g_string_new_len(body, (gssize)start);
	g_string_append(out, glyph);
	if (cursor != NULL)
		*cursor = out->len;
	g_string_append(out, body + offset);
	return g_string_free(out, FALSE);
}
