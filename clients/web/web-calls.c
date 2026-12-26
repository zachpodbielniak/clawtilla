/*
 * web-calls.c - The calls that are on, over any page
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * This client does not take part in a call: it has no way to the
 * microphone and the speaker that the daemon would accept.  It shows that
 * one is on, leads to the session where every word of it is written as it
 * is said, and can hang up.  The slot is on every page, and re-fetches
 * itself on `sse:call` (web-app.c).
 */

#include "web-pages.h"

#define SLOT_ID "calls"

/* A button that sends @member to @action and draws the slot again. */
static HtmxElement *
one_button_form(const gchar *action, const gchar *label, const gchar *member,
                const gchar *id)
{
	HtmxForm *form = htmx_form_new();
	HtmxButton *button = htmx_button_new_with_label(label);

	htmx_element_set_attribute(HTMX_ELEMENT(form), "method", "post");
	htmx_element_set_attribute(HTMX_ELEMENT(form), "action", action);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", action);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", "#" SLOT_ID);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
	clawt_web_add(form, HTMX_ELEMENT(htmx_input_new_hidden(member, id)));
	htmx_element_set_attribute(HTMX_ELEMENT(button), "type", "submit");
	htmx_element_add_class(HTMX_ELEMENT(button), "danger");
	clawt_web_add(form, HTMX_ELEMENT(button));
	return HTMX_ELEMENT(form);
}

static HtmxElement *
read_link(JsonObject *call)
{
	g_autofree gchar *agent = g_uri_escape_string(
		clawt_web_member(call, "agent", ""), NULL, FALSE);
	g_autofree gchar *room = g_uri_escape_string(
		clawt_web_member(call, "room", ""), NULL, FALSE);
	g_autofree gchar *href = g_strdup_printf("/a/%s/chat?session=%s", agent,
	                                         room);
	HtmxA *link = htmx_a_new_with_href(href);

	htmx_node_set_text_content(HTMX_NODE(link), "Read along");
	return HTMX_ELEMENT(link);
}

/*
 * Every call that is on, a line each, and why one could not be hung up.
 * An older daemon knows of no calls, which draws the same nothing.
 */
static HtmxElement *
calls_slot(ClawtWebApp *app, const gchar *notice)
{
	/* A dot would be a class selector: web-app.c sends it undotted. */
	HtmxElement *slot = clawt_web_calls_slot_new("sse:call");
	g_autoptr(JsonNode) reply = clawt_web_app_call_checked(app,
		"call.status", NULL, NULL);
	JsonArray *calls = clawt_web_member_array(clawt_web_root(reply), "calls");
	JsonArray *rings = clawt_web_member_array(clawt_web_root(reply),
	                                          "ringing");
	guint i;

	/* No page has a microphone, so it says who can answer. */
	for (i = 0; rings != NULL && i < json_array_get_length(rings); i++) {
		JsonObject *ring = json_array_get_object_element(rings, i);
		g_autofree gchar *text = clawt_call_ring_line(ring);
		HtmxDiv *line;

		if (text == NULL)
			continue;
		line = htmx_div_new();
		htmx_element_add_class(HTMX_ELEMENT(line), "call-line");
		htmx_element_add_class(HTMX_ELEMENT(line), "call-ringing");
		clawt_web_add(line, clawt_web_text(text, "call-text"));
		clawt_web_add(line, clawt_web_text("Answer in clawtilla-gtk, or with "
			"clawtilla call answer", "call-how"));
		clawt_web_add(line, one_button_form("/calls/decline", "Decline",
			"ring", clawt_web_member(ring, "ring", "")));
		clawt_web_add(slot, HTMX_ELEMENT(line));
	}
	for (i = 0; calls != NULL && i < json_array_get_length(calls); i++) {
		JsonObject *call = json_array_get_object_element(calls, i);
		g_autofree gchar *text = clawt_call_status_line(call);
		HtmxDiv *line;

		if (text == NULL)
			continue;
		line = htmx_div_new();
		htmx_element_add_class(HTMX_ELEMENT(line), "call-line");
		clawt_web_add(line, clawt_web_text(text, "call-text"));
		clawt_web_add(line, read_link(call));
		clawt_web_add(line, one_button_form("/calls/hangup", "Hang up",
			"call", clawt_web_member(call, "call", "")));
		clawt_web_add(slot, HTMX_ELEMENT(line));
	}
	if (notice != NULL)
		clawt_web_add(slot, clawt_web_text(notice, "call-notice"));
	return slot;
}

static HtmxResponse *
slot_response(ClawtWebApp *app, const gchar *notice)
{
	g_autoptr(HtmxElement) slot = calls_slot(app, notice);
	g_autofree gchar *html = htmx_element_render(slot);

	return clawt_web_html_response(html);
}

static HtmxResponse *
on_calls(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	(void)request;
	(void)params;

	return slot_response(user_data, NULL);
}

/* Sends the form's @member with @kind, a call.* frame. */
static HtmxResponse *
send_one(HtmxRequest *request, ClawtWebApp *app, const gchar *kind,
         const gchar *member)
{
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *refusal = NULL;

	clawt_web_payload_set(payload, member,
	                      clawt_web_form_value(request, member));
	reply = clawt_web_app_call_checked(app, kind,
		clawt_web_payload_take(g_steal_pointer(&payload)), &error);
	refusal = clawt_ipc_reply_toast_text(error, reply);
	/* A page with no script goes home, unless there is something to say. */
	if (!htmx_request_is_htmx(request) && refusal == NULL)
		return clawt_web_redirect(request, "/");
	return slot_response(app, refusal);
}

static HtmxResponse *
on_hang_up(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	(void)params;

	return send_one(request, user_data, "call.hangup", "call");
}

static HtmxResponse *
on_decline(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	(void)params;

	return send_one(request, user_data, "call.decline", "ring");
}

void
clawt_web_register_calls(HtmxRouter *router, ClawtWebApp *app)
{
	htmx_router_get(router, "/calls", on_calls, app);
	htmx_router_post(router, "/calls/hangup", on_hang_up, app);
	htmx_router_post(router, "/calls/decline", on_decline, app);
}
