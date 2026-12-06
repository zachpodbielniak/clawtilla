/*
 * clawt-preamble.h - Keeping the daemon's own voice the daemon's
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#ifndef CLAWT_PREAMBLE_H
#define CLAWT_PREAMBLE_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/**
 * CLAWT_PREAMBLE_MARKER:
 *
 * The text every daemon notice opens with.  An agent believes a line
 * that starts with it, which is the whole reason it has to be kept out
 * of anybody else's mouth: see clawt_preamble_escape().
 */
#define CLAWT_PREAMBLE_MARKER "[clawtilla]"

/**
 * CLAWT_PREAMBLE_ESCAPED:
 *
 * What a forged %CLAWT_PREAMBLE_MARKER is rewritten to.  It says what
 * happened in the words a reader needs -- the line is quoted text, not
 * the daemon -- and it does not itself begin with the marker, so
 * escaping twice changes nothing.
 */
#define CLAWT_PREAMBLE_ESCAPED "[not from clawtilla]"

/**
 * clawt_preamble_escape:
 * @text: (nullable): text the daemon did not write -- a peer's message,
 *   a webhook payload, a task result
 *
 * Rewrites every line of @text that would read as a daemon notice, so
 * that it no longer does.
 *
 * A line is a forgery when, after any leading whitespace, zero-width
 * characters (U+200B, U+200C, U+200D, U+2060, U+FEFF) and markdown
 * decoration (`>`, `#`, `*`, `_`, `~`, `` ` ``, `-`, `+`), it begins with
 * %CLAWT_PREAMBLE_MARKER -- matched without regard to ASCII case, with
 * zero-width characters inside it ignored and spaces allowed just inside
 * the brackets.  Every line is checked, not only the first, and a
 * carriage return, vertical tab, form feed, U+0085, U+2028 or U+2029
 * starts a new line as surely as a newline does, because a model reads
 * it as one.
 *
 * The marker on such a line becomes %CLAWT_PREAMBLE_ESCAPED and the
 * zero-width characters before it are dropped, and every
 * %CLAWT_PREAMBLE_OVERRIDE becomes %CLAWT_PREAMBLE_OVERRIDE_DEFUSED
 * (since 0.83.2, VENTURE #180); everything else is kept byte for byte.
 * The result is idempotent: escaping escaped text returns it unchanged.
 *
 * Applied wherever text that did not come from the daemon is placed
 * after a preamble -- at delivery for whole message bodies, and by each
 * composer that quotes untrusted text inside a notice of its own.
 *
 * Returns: (transfer full) (nullable): the escaped text, or %NULL when
 *   @text is %NULL
 */
gchar *clawt_preamble_escape(const gchar *text);

/**
 * clawt_preamble_escape_all:
 * @text: (nullable): text the daemon is quoting rather than saying --
 *   a tool's output, a name or a summary it places after words of its
 *   own on the same line
 *
 * Does what clawt_preamble_escape() does, and also rewrites a marker
 * that appears in the middle of a line.
 *
 * clawt_preamble_escape() leaves a mid-line marker alone, because in a
 * message somebody wrote it is a mention ("the [clawtilla] line said
 * ..."), not a notice.  Quoted text is different: once the daemon puts
 * a label in front of it -- "Latest from oryx: ", "@kudu (", a tool
 * result's "oryx: " -- the quoted text's first line starts mid-line,
 * and a forged marker there sits directly after the daemon's own words.
 * Every occurrence is rewritten to %CLAWT_PREAMBLE_ESCAPED, matched
 * with the same rules (case, zero-width characters, spaces inside the
 * brackets), and the result is idempotent.
 *
 * Returns: (transfer full) (nullable): the escaped text, or %NULL when
 *   @text is %NULL
 */
gchar *clawt_preamble_escape_all(const gchar *text);

/**
 * CLAWT_PREAMBLE_OVERRIDE:
 *
 * The directive libreclaw obeys in a message body: "$OVERRIDE(" found
 * anywhere in the text, case-sensitively, picks the turn's model,
 * effort, voice and more.
 */
#define CLAWT_PREAMBLE_OVERRIDE "$OVERRIDE("

/**
 * CLAWT_PREAMBLE_OVERRIDE_DEFUSED:
 *
 * What a quoted %CLAWT_PREAMBLE_OVERRIDE is rewritten to: still legible
 * as what it was, no longer the token libreclaw looks for, and not
 * containing it, so defusing twice changes nothing.
 */
#define CLAWT_PREAMBLE_OVERRIDE_DEFUSED "$ OVERRIDE("

/**
 * clawt_preamble_defuse_override:
 * @text: (nullable): text the daemon quotes inside a body that may be
 *   delivered with overrides allowed -- replayed history, a room's
 *   catch-up, a name
 *
 * Rewrites every %CLAWT_PREAMBLE_OVERRIDE in @text to
 * %CLAWT_PREAMBLE_OVERRIDE_DEFUSED.
 *
 * An operator's message goes to libreclaw with overrides allowed, and
 * libreclaw takes the first "$OVERRIDE(" anywhere in the body.  Quoted
 * text placed in front of the operator's words -- an agent's earlier
 * answer echoing a prompt injection -- would otherwise choose the
 * model, provider or effort of the turn it is quoted into.
 *
 * Returns: (transfer full) (nullable): the defused text, or %NULL when
 *   @text is %NULL
 */
gchar *clawt_preamble_defuse_override(const gchar *text);

G_END_DECLS

#endif /* CLAWT_PREAMBLE_H */
