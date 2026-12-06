/*
 * daemon-reaction.c - Emoji reactions: one rule for every door
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A reaction reaches the daemon five ways -- a client's message.react,
 * an agent's clawtilla_react, an agent's own libreclaw (chat.reaction),
 * a federated peer, and an agent's emoji-only answer to a person
 * (clawt_daemon_reaction_reply()) -- and all of them end in
 * clawt_daemon_react(), so the normalisation, the transcript line, the
 * event, the federation copy, the note to the author's agent and the
 * wake happen the same way whichever it was.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/* The start of a message, for the line that tells its author. */
#define REACTION_EXCERPT_CHARS (120)

/* clawt_agent_config_get_boolean() for @agent_id, else @fallback. */
static gboolean
agent_flag(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *key,
	gboolean     fallback
){
	ClawtAgent *agent;
	ClawtAgentConfig *config;

	if (self->agents == NULL || agent_id == NULL)
		return fallback;
	agent = clawt_agent_manager_get(self->agents, agent_id);
	if (agent == NULL)
		return fallback;
	config = clawt_agent_get_config(agent);
	return config != NULL ? clawt_agent_config_get_boolean(config, key)
	                      : fallback;
}

gboolean
clawt_daemon_reactions_enabled(
	ClawtDaemon *self,
	const gchar *agent_id
){
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	return agent_flag(self, agent_id, "reactions", TRUE);
}

void
clawt_daemon_reactions_refresh_link(
	ClawtDaemon *self,
	const gchar *agent_id
){
	ClawtAgent *agent;
	ClawtLink *link;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->agents == NULL || agent_id == NULL)
		return;
	agent = clawt_agent_manager_get(self->agents, agent_id);
	link = agent != NULL ? clawt_agent_get_link(agent) : NULL;
	if (link != NULL)
		clawt_link_set_reactions_enabled(link,
			clawt_daemon_reactions_enabled(self, agent_id));
}

/* The start of @body, for a reader who needs to know which message. */
static gchar *
excerpt_of(const gchar *body)
{
	if (body == NULL)
		return NULL;
	if (g_utf8_strlen(body, -1) <= REACTION_EXCERPT_CHARS)
		return g_strdup(body);
	{
		g_autofree gchar *head = g_utf8_substring(body, 0, REACTION_EXCERPT_CHARS);

		return g_strconcat(head, "...", NULL);
	}
}

/*
 * wake_author:
 *
 * A person's reaction on an agent's message, delivered to the agent as
 * a message from them (orchestration.reaction_wakes, default on).  Not
 * recorded in the room: the reaction already shows there, and a second
 * copy in words would say it twice.  The item names no room message, so
 * the turn it starts has nothing to react to -- an emoji answer to a
 * thumbs-up goes back as words, which is the right end to that loop.
 */
static void
wake_author(
	ClawtDaemon  *self,
	const gchar  *room_id,
	ClawtMessage *message,
	const gchar  *sender_id,
	const gchar  *sender_name,
	const gchar  *emoji
){
	const gchar *author = clawt_message_get_sender_id(message);
	ClawtAgent *agent;
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *names = NULL;
	g_autofree gchar *excerpt = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *item_id = NULL;

	agent = self->agents != NULL ? clawt_agent_manager_get(self->agents, author)
	                             : NULL;
	if (agent == NULL || !agent_flag(self, author, "reaction_wakes", TRUE))
		return;

	names = clawt_emoji_describe(emoji);
	excerpt = excerpt_of(clawt_message_get_body(message));
	body = g_strdup_printf("[%s reacted %s%s%s%s to your message: “%s”]",
	                       sender_name != NULL ? sender_name : sender_id, emoji,
	                       names != NULL ? " (" : "", names != NULL ? names : "",
	                       names != NULL ? ")" : "",
	                       excerpt != NULL ? excerpt : "");

	item = clawt_mailbox_item_new(sender_id, author, body);
	clawt_mailbox_item_set_room(item, room_id);
	clawt_mailbox_item_set_invites_reply(item, TRUE);

	item_id = clawt_mailbox_post(clawt_agent_get_mailbox(agent), item, &error);
	if (item_id == NULL) {
		g_warning("reaction: could not wake %s: %s", author,
		          error != NULL ? error->message : "unknown reason");
		return;
	}
	g_info("reaction: %s's %s on %s's message wakes it", sender_id, emoji,
	       author);
	clawt_mailbox_router_drain(self->router, author);
}

/*
 * tell_author:
 *
 * The author's own libreclaw hears about a reaction on its message
 * (chat.reaction, for a plugin or a podomation rule).  Information only:
 * libreclaw does not wake from it on the clawtilla link; the wake above
 * is the daemon's.
 */
static void
tell_author(
	ClawtDaemon  *self,
	const gchar  *room_id,
	ClawtMessage *message,
	const gchar  *sender_id,
	const gchar  *sender_name,
	const gchar  *emoji,
	gboolean      add
){
	const gchar *author = clawt_message_get_sender_id(message);
	ClawtAgent *agent;
	ClawtLink *link;
	g_autofree gchar *excerpt = NULL;
	g_autoptr(GError) error = NULL;

	if (self->agents == NULL || g_strcmp0(author, sender_id) == 0)
		return;
	agent = clawt_agent_manager_get(self->agents, author);
	link = agent != NULL ? clawt_agent_get_link(agent) : NULL;
	if (link == NULL || !clawt_link_is_open(link))
		return;

	excerpt = excerpt_of(clawt_message_get_body(message));
	if (!clawt_link_send_reaction(link, room_id, clawt_message_get_id(message),
	                              emoji, add, sender_id, sender_name, TRUE,
	                              excerpt, &error))
		g_debug("reaction: could not tell %s: %s", author, error->message);
}

gboolean
clawt_daemon_react(
	ClawtDaemon  *self,
	const gchar  *room_id,
	const gchar  *message_id,
	const gchar  *sender_id,
	const gchar  *sender_name,
	const gchar  *emoji,
	gboolean      add,
	const gchar  *from_peer,
	GError      **error
){
	g_autofree gchar *key = NULL;
	g_autoptr(ClawtReaction) reaction = NULL;
	ClawtRoom *room;
	ClawtMessage *message;
	gboolean changed = FALSE;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (room_id == NULL || message_id == NULL || sender_id == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "a reaction needs a room, a message and a sender");
		return FALSE;
	}

	/* 1. One emoji, in the form it is stored and compared in. */
	key = clawt_emoji_reaction_key(emoji);
	if (key == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "'%s' is not one emoji or :shortcode:",
		            emoji != NULL ? emoji : "");
		return FALSE;
	}

	/* 2. The room and the message in it. */
	room = self->rooms != NULL ? clawt_room_manager_get(self->rooms, room_id)
	                           : NULL;
	if (room == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "there is no room '%s'", room_id);
		return FALSE;
	}
	message = clawt_room_get_message(room, message_id);
	if (message == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "there is no message %s in room '%s'", message_id, room_id);
		return FALSE;
	}

	/* 3. The reaction itself: in memory and one transcript line. */
	reaction = clawt_reaction_new(sender_id, sender_name, key, 0);
	if (!clawt_room_react(room, message_id, reaction, add, &changed, error))
		return FALSE;
	if (!changed)
		return TRUE;

	/* 4. Every client redraws the message. */
	if (self->bus != NULL) {
		g_autoptr(ClawtEvent) event = clawt_event_new("message.reaction",
		                                              room_id);

		clawt_event_set_detail(event, "room", room_id);
		clawt_event_set_detail(event, "message", message_id);
		clawt_event_set_detail(event, "from", sender_id);
		clawt_event_set_detail(event, "emoji", key);
		clawt_event_set_detail_int(event, "added", add ? 1 : 0);
		clawt_event_bus_publish(self->bus, event);
	}

	/* 5. A shared room's other fleets get it too: every one but the one
	 *    it came from. */
	clawt_daemon_federation_share_reaction(self, room_id, message_id,
	                                       sender_id, key, add, from_peer);

	/* 6. The author's agent, told; and woken, when a person reacted. */
	tell_author(self, room_id, message, sender_id, sender_name, key, add);
	if (add && clawt_sender_kind_of(sender_id) == CLAWT_SENDER_OPERATOR)
		wake_author(self, room_id, message, sender_id, sender_name, key);

	return TRUE;
}

gboolean
clawt_daemon_reaction_reply(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *room_id,
	const gchar *thread_id,
	const gchar *text
){
	ClawtAgent *agent;
	ClawtMailboxItem *input;
	const gchar *message_id;
	g_auto(GStrv) keys = NULL;
	guint i;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	/* 1. Is the reply one to three emoji and nothing else? */
	if (room_id == NULL || !clawt_emoji_is_reaction(text))
		return FALSE;

	/* 2. Is the turn human-facing?  The message that started it was the
	 *    operator's, it carries no task, and neither does the reply. */
	if (thread_id != NULL && *thread_id != '\0')
		return FALSE;
	agent = self->agents != NULL ? clawt_agent_manager_get(self->agents, agent_id)
	                             : NULL;
	if (agent == NULL || !clawt_daemon_reactions_enabled(self, agent_id))
		return FALSE;
	input = clawt_agent_get_turn_input_in(agent, room_id);
	if (input == NULL ||
	    !clawt_reaction_turn_is_human_facing(clawt_mailbox_item_get_from(input),
	                                         clawt_mailbox_item_get_task_id(input)))
		return FALSE;

	/* 3. Is there a message to put it on?  The one that started the
	 *    turn, never whatever is last in the room. */
	message_id = clawt_agent_get_turn_message_id_in(agent, room_id);
	if (message_id == NULL)
		return FALSE;

	/* 4. One reaction per distinct emoji. */
	keys = clawt_emoji_split_reaction(text);
	if (keys == NULL)
		return FALSE;
	for (i = 0; keys[i] != NULL; i++) {
		g_autoptr(GError) error = NULL;

		if (!clawt_daemon_react(self, room_id, message_id, agent_id,
		                        clawt_agent_get_name(agent), keys[i], TRUE,
		                        NULL, &error)) {
			g_warning("reaction: %s's %s on %s not recorded: %s", agent_id,
			          keys[i], message_id, error->message);
			return FALSE;
		}
	}

	g_info("reaction: %s answered %s in %s with %u reaction(s)", agent_id,
	       message_id, room_id, i);
	return TRUE;
}
