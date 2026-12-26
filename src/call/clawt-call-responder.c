/*
 * clawt-call-responder.c - The agent, as the voice engine sees it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <ai-glib.h>
#include <string.h>

#include "call/clawt-call-responder.h"
#include "call/clawt-call-transport.h"

struct _ClawtCallResponder {
	GObject parent_instance;

	guint64  turn;       /* the one being answered, or 0 */
	gboolean said;       /* some of its reply has been handed over */
	gboolean can_join;
};

enum { SIGNAL_NOTE, N_SIGNALS };
static guint signals[N_SIGNALS];

static void responder_iface_init(AiVoiceResponderInterface *iface);

G_DEFINE_TYPE_WITH_CODE(ClawtCallResponder, clawt_call_responder, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_VOICE_RESPONDER, responder_iface_init))

/* A note about @turn; the caller adds to it and sends it. */
static JsonObject *
note_new(const gchar *kind, guint64 turn)
{
	JsonObject *note = json_object_new();

	json_object_set_string_member(note, "kind", kind);
	json_object_set_int_member(note, "turn", (gint64)turn);
	return note;
}

static void
send_note(ClawtCallResponder *self, JsonObject *note)
{
	g_signal_emit(self, signals[SIGNAL_NOTE], 0, note);
	json_object_unref(note);
}

/*
 * The voice engine puts a name before what each person says, one to a
 * line.  Here there is only one person, whom the agent knows already.
 */
static gchar *
dup_words(const gchar *text)
{
	static const gchar name[] = "[" CLAWT_CALL_TRANSPORT_CALLER_NAME "]: ";
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	guint i;

	for (i = 0; lines[i] != NULL; i++)
		if (g_str_has_prefix(lines[i], name))
			memmove(lines[i], lines[i] + sizeof name - 1,
			        strlen(lines[i]) - (sizeof name - 1) + 1);
	return g_strjoinv("\n", lines);
}

static void
responder_submit(AiVoiceResponder *responder, guint64 turn, const gchar *text)
{
	ClawtCallResponder *self = CLAWT_CALL_RESPONDER(responder);
	JsonObject *note = note_new("ask", turn);
	g_autofree gchar *words = dup_words(text);

	self->turn = turn;
	self->said = FALSE;
	json_object_set_string_member(note, "text", words);
	send_note(self, note);
}

static gboolean
responder_join(AiVoiceResponder *responder, guint64 running, guint64 turn,
               const gchar *text)
{
	ClawtCallResponder *self = CLAWT_CALL_RESPONDER(responder);
	g_autofree gchar *words = dup_words(text);
	JsonObject *note;

	if (!self->can_join || running != self->turn)
		return FALSE;

	self->turn = turn;
	self->said = FALSE;
	note = note_new("join", turn);
	json_object_set_int_member(note, "running", (gint64)running);
	json_object_set_string_member(note, "text", words);
	send_note(self, note);
	return TRUE;
}

static void
responder_spoken(AiVoiceResponder *responder, guint64 turn, const gchar *text)
{
	JsonObject *note = note_new("heard", turn);

	json_object_set_string_member(note, "text", text);
	send_note(CLAWT_CALL_RESPONDER(responder), note);
}

static void
responder_interrupt(AiVoiceResponder *responder, guint64 turn,
                    AiVoiceInterruptReason reason)
{
	JsonObject *note = note_new("interrupted", turn);
	g_autoptr(GEnumClass) klass =
		g_type_class_ref(AI_TYPE_VOICE_INTERRUPT_REASON);
	GEnumValue *value = g_enum_get_value(klass, (gint)reason);

	json_object_set_string_member(note, "reason",
	                              value != NULL ? value->value_nick : "error");
	/* Talked over, the work may still be wanted; else nobody wants it. */
	json_object_set_boolean_member(note, "stop",
	                               reason != AI_VOICE_INTERRUPT_BARGE_IN);
	send_note(CLAWT_CALL_RESPONDER(responder), note);
}

static void
responder_stop(AiVoiceResponder *responder)
{
	CLAWT_CALL_RESPONDER(responder)->turn = 0;
}

static void
responder_iface_init(AiVoiceResponderInterface *iface)
{
	iface->submit = responder_submit;
	iface->join = responder_join;
	iface->spoken = responder_spoken;
	iface->interrupt = responder_interrupt;
	iface->stop = responder_stop;
}

static void
take_tool(ClawtCallResponder *self, JsonObject *note, gboolean started)
{
	const gchar *name = json_object_get_string_member_with_default(note,
		"name", "tool");
	const gchar *id = json_object_get_string_member_with_default(note,
		"id", name);
	g_autoptr(AiToolUse) use = ai_tool_use_new(id, name, NULL);
	g_autoptr(AiEvent) event = NULL;

	if (started) {
		event = ai_event_new_tool_started(use);
	} else {
		g_autoptr(AiToolResult) result = ai_tool_result_new(id, "", FALSE);

		event = ai_event_new_tool_finished(use, result);
	}
	ai_voice_responder_emit_event(AI_VOICE_RESPONDER(self), self->turn, event);
}

gboolean
clawt_call_responder_take(ClawtCallResponder *self, JsonObject *note)
{
	const gchar *kind;
	const gchar *text;
	gboolean over;

	g_return_val_if_fail(CLAWT_IS_CALL_RESPONDER(self), FALSE);
	g_return_val_if_fail(note != NULL, FALSE);

	kind = json_object_get_string_member_with_default(note, "kind", "");
	text = json_object_get_string_member_with_default(note, "text", NULL);
	over = self->turn == 0 ||
	       json_object_get_int_member_with_default(note, "turn", 0) !=
	       (gint64)self->turn;

	if (g_str_equal(kind, "text")) {
		if (!over && text != NULL && *text != '\0') {
			self->said = TRUE;
			ai_voice_responder_emit_text(AI_VOICE_RESPONDER(self),
			                             self->turn, text);
		}
	} else if (g_str_equal(kind, "tool") || g_str_equal(kind, "tool_end")) {
		if (!over)
			take_tool(self, note, g_str_equal(kind, "tool"));
	} else if (g_str_equal(kind, "finished")) {
		const gchar *failed = json_object_get_string_member_with_default(
			note, "error", NULL);
		g_autoptr(GError) error = NULL;
		guint64 turn = self->turn;

		if (over)
			return TRUE;
		if (failed != NULL)
			error = g_error_new_literal(CLAWT_ERROR, CLAWT_ERROR_FAILED,
			                            failed);
		self->turn = 0;
		/* The whole reply only when none of it came in pieces. */
		ai_voice_responder_emit_finished(AI_VOICE_RESPONDER(self), turn,
			self->said ? NULL : text, error);
	} else {
		return FALSE;
	}

	return TRUE;
}

void
clawt_call_responder_set_can_join(ClawtCallResponder *self, gboolean can_join)
{
	g_return_if_fail(CLAWT_IS_CALL_RESPONDER(self));

	self->can_join = can_join;
}

ClawtCallResponder *
clawt_call_responder_new(void)
{
	return g_object_new(CLAWT_TYPE_CALL_RESPONDER, NULL);
}

static void
clawt_call_responder_class_init(ClawtCallResponderClass *klass)
{
	/**
	 * ClawtCallResponder::note:
	 * @self: the responder
	 * @note: (type JsonObject): `ask`, `join`, `heard` or `interrupted`
	 *
	 * Something for the agent to know.
	 *
	 * Since: 0.107.0
	 */
	signals[SIGNAL_NOTE] = g_signal_new("note", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		JSON_TYPE_OBJECT);
}

static void
clawt_call_responder_init(ClawtCallResponder *self)
{
	(void)self;
}
