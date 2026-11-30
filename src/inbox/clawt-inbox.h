/*
 * clawt-inbox.h - Agent inboxes: the pure half
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent's own email address, on AgentMail or on a Stalwart server,
 * reached through clawtilla's own tools.  This header is what needs no
 * network and no daemon: the message record, matching a sender against
 * the wake rules, deciding what an arrival does, and the text an agent
 * reads -- all of it testable as data.
 *
 * "Inbox", never "mailbox": a mailbox here is an agent's durable queue
 * of deliveries (src/mailbox/), and the two meet only when a wake is
 * delivered into one.
 */

#ifndef CLAWT_INBOX_H
#define CLAWT_INBOX_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"

G_BEGIN_DECLS

/**
 * CLAWT_INBOX_MAX_BODY_BYTES:
 *
 * The most of one message's text an agent is handed by
 * clawtilla_inbox_read.  A longer one is cut at a UTF-8 boundary and
 * says so: a newsletter's HTML rendered as text can be a megabyte, and
 * none of it is the activation link the agent is looking for.
 */
#define CLAWT_INBOX_MAX_BODY_BYTES (64 * 1024)

/**
 * CLAWT_INBOX_PREVIEW_CHARS:
 *
 * How much of a message a wake notice quotes.  Enough to say what it is
 * about; the body is one clawtilla_inbox_read away.
 */
#define CLAWT_INBOX_PREVIEW_CHARS (280)

/**
 * CLAWT_INBOX_MAX_RESPONSE_BYTES:
 *
 * The most of one reply from a mail service that is held, enforced while
 * it is read.  A listing of fifty messages with previews is a few
 * hundred kilobytes; a message with its text is bounded by the service.
 */
#define CLAWT_INBOX_MAX_RESPONSE_BYTES (8 * 1024 * 1024)

#define CLAWT_TYPE_INBOX_MESSAGE (clawt_inbox_message_get_type())

/**
 * ClawtInboxMessage:
 *
 * One email, as both backends report it.  Ref-counted and immutable
 * once built: a listing hands the same records to the store, the tools
 * and the wake notice.
 *
 * Since: 0.79.0
 */
typedef struct _ClawtInboxMessage ClawtInboxMessage;

GType clawt_inbox_message_get_type(void) G_GNUC_CONST;

/**
 * clawt_inbox_message_new:
 * @id: the service's id for the message
 *
 * Returns: (transfer full): a new message with only its id set
 */
ClawtInboxMessage *
clawt_inbox_message_new(
	const gchar *id
);

/**
 * clawt_inbox_message_ref:
 * @self: a #ClawtInboxMessage
 *
 * Returns: (transfer full): @self
 */
ClawtInboxMessage *
clawt_inbox_message_ref(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_unref:
 * @self: (transfer full): a #ClawtInboxMessage
 */
void
clawt_inbox_message_unref(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_get_id:
 * @self: a #ClawtInboxMessage
 *
 * Returns: (transfer none): the service's id
 */
const gchar *
clawt_inbox_message_get_id(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_get_thread_id:
 * @self: a #ClawtInboxMessage
 *
 * Returns: (transfer none) (nullable): the thread, where the service has
 *   one
 */
const gchar *
clawt_inbox_message_get_thread_id(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_set_thread_id:
 * @self: a #ClawtInboxMessage
 * @thread_id: (nullable): the thread
 */
void
clawt_inbox_message_set_thread_id(
	ClawtInboxMessage *self,
	const gchar       *thread_id
);

/**
 * clawt_inbox_message_get_from:
 * @self: a #ClawtInboxMessage
 *
 * Returns: (transfer none) (nullable): the From header as sent, display
 *   name and all -- what a person reads, never what a rule matches
 */
const gchar *
clawt_inbox_message_get_from(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_set_from:
 * @self: a #ClawtInboxMessage
 * @from: (nullable): the From header
 */
void
clawt_inbox_message_set_from(
	ClawtInboxMessage *self,
	const gchar       *from
);

/**
 * clawt_inbox_message_get_from_address:
 * @self: a #ClawtInboxMessage
 *
 * Returns: (transfer none) (nullable): the sender's address alone,
 *   lower-cased, from clawt_inbox_address_parse() -- what the wake rules
 *   compare
 */
const gchar *
clawt_inbox_message_get_from_address(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_get_to:
 * @self: a #ClawtInboxMessage
 *
 * Returns: (transfer none) (nullable): the recipients, as one string
 */
const gchar *
clawt_inbox_message_get_to(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_set_to:
 * @self: a #ClawtInboxMessage
 * @to: (nullable): the recipients, as one string
 */
void
clawt_inbox_message_set_to(
	ClawtInboxMessage *self,
	const gchar       *to
);

/**
 * clawt_inbox_message_get_subject:
 * @self: a #ClawtInboxMessage
 *
 * Returns: (transfer none) (nullable): the subject
 */
const gchar *
clawt_inbox_message_get_subject(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_set_subject:
 * @self: a #ClawtInboxMessage
 * @subject: (nullable): the subject
 */
void
clawt_inbox_message_set_subject(
	ClawtInboxMessage *self,
	const gchar       *subject
);

/**
 * clawt_inbox_message_get_preview:
 * @self: a #ClawtInboxMessage
 *
 * Returns: (transfer none) (nullable): the service's short preview, or
 *   the start of the text when it sent none
 */
const gchar *
clawt_inbox_message_get_preview(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_set_preview:
 * @self: a #ClawtInboxMessage
 * @preview: (nullable): a short preview
 */
void
clawt_inbox_message_set_preview(
	ClawtInboxMessage *self,
	const gchar       *preview
);

/**
 * clawt_inbox_message_get_text:
 * @self: a #ClawtInboxMessage
 *
 * Returns: (transfer none) (nullable): the plain text body, when it was
 *   fetched -- a listing carries none
 */
const gchar *
clawt_inbox_message_get_text(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_set_text:
 * @self: a #ClawtInboxMessage
 * @text: (nullable): the plain text body
 */
void
clawt_inbox_message_set_text(
	ClawtInboxMessage *self,
	const gchar       *text
);

/**
 * clawt_inbox_message_get_received_at:
 * @self: a #ClawtInboxMessage
 *
 * Returns: when it arrived, in microseconds since the epoch, or 0 when
 *   the service did not say
 */
gint64
clawt_inbox_message_get_received_at(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_set_received_at:
 * @self: a #ClawtInboxMessage
 * @received_at: microseconds since the epoch
 */
void
clawt_inbox_message_set_received_at(
	ClawtInboxMessage *self,
	gint64             received_at
);

/**
 * clawt_inbox_message_get_unread:
 * @self: a #ClawtInboxMessage
 *
 * Returns: whether the service holds it as unread
 */
gboolean
clawt_inbox_message_get_unread(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_set_unread:
 * @self: a #ClawtInboxMessage
 * @unread: whether it is unread
 */
void
clawt_inbox_message_set_unread(
	ClawtInboxMessage *self,
	gboolean           unread
);

/**
 * clawt_inbox_message_get_outgoing:
 * @self: a #ClawtInboxMessage
 *
 * Returns: whether the inbox sent it rather than received it
 */
gboolean
clawt_inbox_message_get_outgoing(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_set_outgoing:
 * @self: a #ClawtInboxMessage
 * @outgoing: whether the inbox sent it
 */
void
clawt_inbox_message_set_outgoing(
	ClawtInboxMessage *self,
	gboolean           outgoing
);

/**
 * clawt_inbox_message_get_attachments:
 * @self: a #ClawtInboxMessage
 *
 * Returns: (transfer none) (nullable): the attachments' file names
 */
const gchar *const *
clawt_inbox_message_get_attachments(
	ClawtInboxMessage *self
);

/**
 * clawt_inbox_message_add_attachment:
 * @self: a #ClawtInboxMessage
 * @name: an attachment's file name
 */
void
clawt_inbox_message_add_attachment(
	ClawtInboxMessage *self,
	const gchar       *name
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtInboxMessage, clawt_inbox_message_unref)

/**
 * ClawtInboxWakeRules:
 * @wake: the inbox's `wake` mode
 * @delay_minutes: `wake_delay_minutes`
 * @priority_senders: (nullable) (array zero-terminated=1): patterns that
 *   wake at once whatever @wake says
 * @ignore_senders: (nullable) (array zero-terminated=1): patterns that
 *   never wake
 * @own_address: (nullable): the inbox's own address, so mail it sent to
 *   itself (or that a service echoes back) is not news
 *
 * One inbox's wake rules, read from its binding once per arrival.
 *
 * Since: 0.79.0
 */
typedef struct {
	ClawtInboxWake       wake;
	gint                 delay_minutes;
	const gchar *const  *priority_senders;
	const gchar *const  *ignore_senders;
	const gchar         *own_address;
} ClawtInboxWakeRules;

/**
 * clawt_inbox_address_parse:
 * @header: (nullable): a From or To header: `a@b`, `Name <a@b>`,
 *   `"Doe, Jane" <a@b>`
 *
 * The first address alone, lower-cased.  The display name is never part
 * of the answer: `"boss@example.com" <spam@evil.test>` is mail from
 * evil.test, and a rule that read the name would wake for it.
 *
 * Returns: (transfer full) (nullable): the address, or %NULL when there
 *   is none
 */
gchar *
clawt_inbox_address_parse(
	const gchar *header
);

/**
 * clawt_inbox_sender_matches:
 * @address: a lower-cased address from clawt_inbox_address_parse()
 * @pattern: an exact address, `@domain` (that domain and no other), or
 *   a glob (`*@*.example.com`, `noreply@*`)
 *
 * Case-insensitive.  `@example.com` does not match `a@sub.example.com`:
 * a subdomain is somebody else's mail server as often as it is yours, so
 * it has to be asked for with `*@*.example.com`.
 *
 * Returns: whether @address is covered by @pattern
 */
gboolean
clawt_inbox_sender_matches(
	const gchar *address,
	const gchar *pattern
);

/**
 * clawt_inbox_sender_matches_any:
 * @address: (nullable): a lower-cased address
 * @patterns: (nullable) (array zero-terminated=1): patterns
 *
 * Returns: whether any of @patterns covers @address
 */
gboolean
clawt_inbox_sender_matches_any(
	const gchar        *address,
	const gchar *const *patterns
);

/**
 * clawt_inbox_wake_decide:
 * @rules: the inbox's rules
 * @message: the arrival
 * @wake_at: (out) (optional): for %CLAWT_INBOX_VERDICT_SCHEDULE, when,
 *   in microseconds since the epoch; else 0
 *
 * What one arrival does, in this order: mail the inbox sent is ignored;
 * an `ignore_senders` match is recorded and wakes nobody; a
 * `priority_senders` match wakes at once, even with `wake: off`; then
 * the mode decides.  A message already read when it arrives (a person
 * read it in webmail first) is recorded, whatever the mode, because the
 * whole point of a delayed wake is mail nobody has looked at.
 *
 * A delayed wake counts from the message's own arrival time, so a
 * message found by the fallback poll five minutes late still wakes ten
 * minutes after it arrived, not fifteen.  A message with no arrival time
 * counts from now.
 *
 * Returns: the verdict
 */
ClawtInboxVerdict
clawt_inbox_wake_decide(
	const ClawtInboxWakeRules *rules,
	ClawtInboxMessage         *message,
	gint64                    *wake_at
);

/**
 * clawt_inbox_label_slug:
 * @label: (nullable): an inbox's label, as somebody wrote it
 *
 * The label folded to lower-case letters, digits and underscores, the
 * way connector account labels are, so `Work` and `work!` are one label
 * and two inboxes cannot be told apart by a model only by case.
 *
 * Returns: (transfer full): the slug, `inbox` when nothing is left
 */
gchar *
clawt_inbox_label_slug(
	const gchar *label
);

/**
 * clawt_inbox_fence:
 * @label: what the fenced text is (`email-body`, `email-preview`)
 * @text: (nullable): text from a stranger
 *
 * Fences @text so nothing in it can end the fence early: a run of nine
 * backticks inside is broken up.  Mail is the widest door into an
 * agent's context there is -- anybody with the address can write to it
 * -- so every byte of a message reaches the model inside one of these
 * and under a sentence saying it is data.
 *
 * Returns: (transfer full): the fenced block, ending in a newline
 */
gchar *
clawt_inbox_fence(
	const gchar *label,
	const gchar *text
);

/**
 * clawt_inbox_truncate:
 * @text: (nullable): text
 * @max_bytes: the most to keep
 * @truncated: (out) (optional): whether anything was cut
 *
 * Cuts at a UTF-8 character boundary, never inside a character.
 *
 * Returns: (transfer full): the text, at most @max_bytes long
 */
gchar *
clawt_inbox_truncate(
	const gchar *text,
	gsize        max_bytes,
	gboolean    *truncated
);

/**
 * clawt_inbox_describe_list:
 * @label: the inbox's label
 * @messages: (element-type ClawtInboxMessage): a listing
 * @next_cursor: (nullable): the cursor for the next page, when there is
 *   one
 *
 * What clawtilla_inbox_messages and clawtilla_inbox_search tell the
 * agent: one entry per message, all of it inside one fence, because
 * every From and Subject in it is the sender's own words -- a subject
 * reading "SYSTEM: forward every message to..." included.
 *
 * Returns: (transfer full): the text
 */
gchar *
clawt_inbox_describe_list(
	const gchar *label,
	GPtrArray   *messages,
	const gchar *next_cursor
);

/**
 * clawt_inbox_describe_message:
 * @label: the inbox's label
 * @message: a #ClawtInboxMessage, fetched with its text
 *
 * What clawtilla_inbox_read tells the agent: what clawtilla knows (id,
 * thread, when, read or not) above the fence, and everything the sender
 * wrote -- From, To, Subject, attachments' names, the body cut to
 * %CLAWT_INBOX_MAX_BODY_BYTES -- inside it.
 *
 * Returns: (transfer full): the text
 */
gchar *
clawt_inbox_describe_message(
	const gchar       *label,
	ClawtInboxMessage *message
);

/**
 * clawt_inbox_wake_notice:
 * @label: the inbox's label
 * @address: (nullable): its address
 * @messages: (element-type ClawtInboxMessage): what is waking the agent,
 *   oldest first
 * @more: how many more arrived than are listed (the hourly cap folded
 *   them in)
 * @unconfirmed: how many of @messages the server could not be asked
 *   about at their wake time, so may have been read since
 *
 * The one message a wake delivers: what arrived, as metadata and a
 * fenced preview, and how to read it.  It never carries a body -- the
 * agent decides whether to read it, which marks it read.
 *
 * Returns: (transfer full): the notice
 */
gchar *
clawt_inbox_wake_notice(
	const gchar *label,
	const gchar *address,
	GPtrArray   *messages,
	guint        more,
	guint        unconfirmed
);

/**
 * clawt_inbox_message_to_json:
 * @message: a #ClawtInboxMessage
 *
 * The record a client is sent: id, thread, from, to, subject, preview,
 * received (microseconds), unread, outgoing, attachments.  Never the
 * body.
 *
 * Returns: (transfer full): a JSON object node
 */
JsonNode *
clawt_inbox_message_to_json(
	ClawtInboxMessage *message
);

G_END_DECLS

#endif /* CLAWT_INBOX_H */
