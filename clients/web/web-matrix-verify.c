/*
 * web-matrix-verify.c - Matrix device verification on the integration page
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #476.  Mirrors clients/gtk/gtk-matrix-verify.c: a Matrix
 * integration's page gets a Device verification card -- start a
 * verification with somebody, bootstrap the account's cross-signing with
 * its password, and see where the recovery key is kept.  The comparison
 * itself is a prompt over whatever page is open (web-verify-prompt.c),
 * and a card on the Decisions page, drawn by web-decisions.c.
 *
 * The bootstrap's answer is the one page that shows the recovery key:
 * drawn as text, sent with Cache-Control: no-store, and never put in a
 * URL or a redirect.  The password is a password input that is never
 * filled back in.
 *
 * Start and bootstrap wait for the agent and its homeserver, so their
 * pages are deferred responses (htmx-glib): the request goes out with
 * clawt_client_request_async() and the page is answered when the daemon
 * answers, or -- past a wait longer than the daemon's own -- with a page
 * saying it is still going.  The server's loop never waits on them.
 * The form's own copy of the password is htmx-glib's and the IPC
 * client's line is wiped by ClawtClient; the HTTP request body and
 * libsoup's buffers are beyond reach (docs/ipc-protocol.org).
 */

#include "web-pages.h"

#include <string.h>

/* The agent ids, NULL-terminated, from agent.list. */
static GPtrArray *
agent_ids(ClawtWebApp *app)
{
	g_autoptr(JsonNode) reply = clawt_web_app_call(app, "agent.list", NULL);
	JsonArray *agents = clawt_web_member_array(clawt_web_root(reply),
	                                           "agents");
	GPtrArray *ids = g_ptr_array_new_with_free_func(g_free);
	guint i;

	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++)
		g_ptr_array_add(ids, g_strdup(clawt_web_member(
			json_array_get_object_element(agents, i), "id", "?")));
	g_ptr_array_add(ids, NULL);

	return ids;
}

/* A password input in a labelled field, never filled in. */
static HtmxElement *
password_field(const gchar *label_text, const gchar *name)
{
	g_autoptr(HtmxDiv) field = htmx_div_new();
	g_autoptr(HtmxLabel) label = htmx_label_new_with_text(label_text);
	g_autoptr(HtmxInput) input = htmx_input_new(HTMX_INPUT_PASSWORD);

	htmx_element_add_class(HTMX_ELEMENT(field), "field");
	htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(label));
	htmx_input_set_name(input, name);
	htmx_element_set_attribute(HTMX_ELEMENT(input), "autocomplete", "off");
	htmx_node_add_child(HTMX_NODE(field), HTMX_NODE(input));

	return HTMX_ELEMENT(g_steal_pointer(&field));
}

static HtmxElement *
submit_row(const gchar *label)
{
	g_autoptr(HtmxDiv) row = htmx_div_new();
	g_autoptr(HtmxButton) go = clawt_web_button(label, "primary");

	htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
	htmx_element_set_attribute(HTMX_ELEMENT(go), "type", "submit");
	htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(go));

	return HTMX_ELEMENT(g_steal_pointer(&row));
}

HtmxElement *
clawt_web_matrix_verify_card(ClawtWebApp *app, const gchar *integration)
{
	g_autoptr(HtmxDiv) card = clawt_web_card(
		"Device verification",
		"Verify an agent's Matrix device with somebody, or set up its "
		"cross-signing. The emoji open over the page when they arrive, "
		"and the card is in Decisions too.");
	HtmxElement *body = clawt_web_card_body(card);
	g_autofree gchar *escaped = g_uri_escape_string(integration, NULL, FALSE);
	g_autofree gchar *start_action = g_strdup_printf(
		"/settings/integrations/%s/matrix-verify/start", escaped);
	g_autofree gchar *bootstrap_action = g_strdup_printf(
		"/settings/integrations/%s/matrix-verify/bootstrap", escaped);
	g_autofree gchar *status_action = g_strdup_printf(
		"/settings/integrations/%s/matrix-verify/status", escaped);
	g_autoptr(GPtrArray) ids = agent_ids(app);
	g_autoptr(HtmxForm) start = clawt_web_form(start_action);
	g_autoptr(HtmxForm) bootstrap = clawt_web_form(bootstrap_action);
	g_autoptr(HtmxForm) status = clawt_web_form(status_action);

	clawt_web_add(start, clawt_web_select_field(
		"Agent", "agent", (const gchar *const *)ids->pdata, NULL, NULL));
	clawt_web_add(start, clawt_web_field(
		"Verify with (user id)", "user", NULL, "@someone:example.org"));
	clawt_web_add(start, clawt_web_field(
		"Their device (optional)", "device", NULL,
		"Without one, the request goes to an encrypted room you share"));
	htmx_node_add_child(HTMX_NODE(start), HTMX_NODE(submit_row(
		"Start verification")));
	htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(start));

	clawt_web_add(body, clawt_web_text(
		"Cross-signing: the account's password is used once, for this, and "
		"never stored. The recovery key is shown once and kept 0600 on the "
		"daemon's machine.", "small muted"));
	clawt_web_add(bootstrap, clawt_web_select_field(
		"Agent", "agent", (const gchar *const *)ids->pdata, NULL, NULL));
	htmx_node_add_child(HTMX_NODE(bootstrap), HTMX_NODE(password_field(
		"Account password", "password")));
	clawt_web_add(bootstrap, clawt_web_switch_field(
		"Replace existing cross-signing keys", "reset",
		"Everyone who verified the agent sees its identity reset", FALSE));
	clawt_web_add(bootstrap, clawt_web_switch_field(
		"Give up on a bootstrap that timed out", "abandon_late",
		"Only when the last one timed out: a key it sends later is not "
		"written", FALSE));
	htmx_node_add_child(HTMX_NODE(bootstrap), HTMX_NODE(submit_row(
		"Bootstrap cross-signing")));
	htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(bootstrap));

	clawt_web_add(status, clawt_web_select_field(
		"Agent", "agent", (const gchar *const *)ids->pdata, NULL, NULL));
	htmx_node_add_child(HTMX_NODE(status), HTMX_NODE(submit_row(
		"Where is its recovery key?")));
	htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(status));

	return HTMX_ELEMENT(g_steal_pointer(&card));
}

/* ── The answers ─────────────────────────────────────────────────── */

/* A result page: one card, and the way back. */
static HtmxResponse *
result_page(ClawtWebApp *app, HtmxRequest *request, const gchar *integration,
            HtmxElement *card, gboolean secret)
{
	g_autoptr(HtmxDiv) wrap = htmx_div_new();
	g_autoptr(HtmxDiv) pad = htmx_div_new();
	g_autofree gchar *escaped = g_uri_escape_string(integration, NULL, FALSE);
	g_autofree gchar *back = g_strdup_printf("/settings/integrations/%s",
	                                         escaped);
	g_autoptr(HtmxA) link = htmx_a_new_with_href(back);
	g_autofree gchar *html = NULL;
	HtmxResponse *response;

	htmx_element_add_class(HTMX_ELEMENT(wrap), "view");
	htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");
	clawt_web_add(pad, clawt_web_section_title("Device verification"));
	htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(card));
	htmx_node_set_text_content(HTMX_NODE(link), "Back to the integration");
	htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(link));
	htmx_node_add_child(HTMX_NODE(wrap), HTMX_NODE(pad));

	html = clawt_web_shell_page(app, "Device verification",
	                            HTMX_ELEMENT(wrap), request);
	response = clawt_web_html_response(html);

	/* The recovery key's page is never kept by anything in between. */
	if (secret)
		htmx_response_add_header(response, "Cache-Control", "no-store");

	if (secret)
		explicit_bzero(html, strlen(html));

	return response;
}

/*
 * How long a page waits for the daemon's answer, in milliseconds.
 *
 * Longer than the daemon gives the agent (three minutes,
 * CLAWT_MATRIX_VERIFY_REQUEST_SECONDS), so the daemon's own "timed out"
 * is what the operator reads -- never a page that gave up first while
 * the bootstrap went on and succeeded, which is what made somebody
 * retry with reset and reset cross-signing for everyone.  A test
 * shortens it.
 */
#define WEB_MATRIX_VERIFY_WAIT_MS (240 * 1000)

static guint web_wait_ms = WEB_MATRIX_VERIFY_WAIT_MS;

/*
 * One start or bootstrap in flight.  The page is a deferred response:
 * the server keeps serving everything else while the daemon works, and
 * the answer -- or, past web_wait_ms, a page saying it is still going --
 * completes it.  Two holders: the request's callback and the timer.
 */
typedef struct {
	ClawtWebApp  *app;          /* reffed */
	HtmxRequest  *request;      /* reffed until the page is answered */
	HtmxResponse *deferred;     /* reffed */
	GCancellable *cancellable;  /* ends the request when the page gives up */
	gchar        *integration;
	gboolean      bootstrap;
	gboolean      done;
	GSource      *timer;        /* owned */
} WebCall;

/* For tests: requests let go of, and requests cancelled. */
static gint web_wiped_requests = 0;
static gint web_cancelled_requests = 0;

/*
 * Lets go of the POST once its page is answered: the request is what
 * holds the form, the bootstrap's password among it.  The body and the
 * password field are overwritten here, now -- htmx-glib wipes both again
 * when the request is freed, and the server wiped libsoup's copy when the
 * handler returned -- so the password lives no longer than the page.
 */
static void
web_call_let_go(WebCall *call)
{
	g_autoptr(HtmxRequest) request = g_steal_pointer(&call->request);
	GHashTable *form;
	const gchar *body;

	if (request == NULL)
		return;

	body = htmx_request_get_body(request);
	if (body != NULL)
		explicit_bzero((gchar *)body, strlen(body));

	form = htmx_request_get_form_data(request);
	if (form != NULL) {
		const gchar *password = g_hash_table_lookup(form, "password");

		if (password != NULL)
			explicit_bzero((gchar *)password, strlen(password));
	}

	g_atomic_int_inc(&web_wiped_requests);
}

static void
web_call_clear(gpointer data)
{
	WebCall *call = data;

	if (call->timer != NULL) {
		g_source_destroy(call->timer);
		g_source_unref(call->timer);
	}
	web_call_let_go(call);
	g_object_unref(call->app);
	g_clear_object(&call->cancellable);
	g_object_unref(call->deferred);
	g_free(call->integration);
}

/* The answer, drawn: what start and bootstrap say. */
static HtmxResponse *
answer_page(WebCall *call, JsonNode *reply, const GError *error)
{
	g_autoptr(HtmxDiv) card = clawt_web_card(
		call->bootstrap ? "Cross-signing" : "Start a verification", NULL);
	HtmxElement *body = clawt_web_card_body(card);
	JsonObject *root;
	const gchar *key;
	HtmxResponse *response;

	if (reply == NULL) {
		clawt_web_add(body, clawt_web_notice(
			error != NULL ? error->message : "the daemon did not answer",
			"bad"));
		return result_page(call->app, call->request, call->integration,
		                   HTMX_ELEMENT(card), FALSE);
	}

	if (!call->bootstrap) {
		clawt_web_add(body, clawt_web_notice(
			"Asked. When the emoji arrive they open over this page to "
			"compare; the card is in Decisions too.", "good"));
		return result_page(call->app, call->request, call->integration,
		                   HTMX_ELEMENT(card), FALSE);
	}

	root = clawt_web_root(reply);
	key = clawt_web_member(root, "recovery_key", "?");

	clawt_web_add(body, clawt_web_text(
		"Cross-signing is set up. Write this recovery key down now: it "
		"restores the agent's keys, and this is the only time it is "
		"shown.", "lede"));
	{
		g_autoptr(HtmxElement) pre = HTMX_ELEMENT(htmx_pre_new());

		htmx_node_set_text_content(HTMX_NODE(pre), key);
		htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(pre));
	}

	if (clawt_web_member(root, "recovery_key_file", NULL) != NULL) {
		g_autofree gchar *kept = g_strdup_printf(
			"A copy is kept, 0600, at %s",
			clawt_web_member(root, "recovery_key_file", "?"));

		clawt_web_add(body, clawt_web_text(kept, "small muted mono"));
	} else {
		g_autofree gchar *why = g_strdup_printf(
			"No copy could be kept: %s",
			clawt_web_member(root, "recovery_key_file_error",
			                 "the daemon did not say why"));

		clawt_web_add(body, clawt_web_notice(why, "warn"));
	}

	response = result_page(call->app, call->request, call->integration,
	                       HTMX_ELEMENT(card), TRUE);

	/* The page has its own copy now; the reply's goes. */
	if (key != NULL)
		explicit_bzero((gchar *)key, strlen(key));

	return response;
}

static void
web_call_release(gpointer data)
{
	g_rc_box_release_full(data, web_call_clear);
}

static void
web_call_finish(WebCall *call, HtmxResponse *final)
{
	call->done = TRUE;
	htmx_response_complete(call->deferred, final);
	g_object_unref(final);
	web_call_let_go(call);

	if (call->timer != NULL) {
		g_source_destroy(call->timer);
		g_clear_pointer(&call->timer, g_source_unref);
	}
}

static void
on_call_answered(GObject *source, GAsyncResult *result, gpointer user_data)
{
	WebCall *call = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;

	reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);

	if (g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_CANCELLED))
		g_atomic_int_inc(&web_cancelled_requests);

	/*
	 * Past the page's wait the operator was already told it is still
	 * going, and the request was cancelled then; anything that comes
	 * later is the daemon's to keep (a late key is in its file, and in
	 * the notification list), and is dropped here.
	 */
	if (!call->done)
		web_call_finish(call, answer_page(call, reply, error));
	else if (reply != NULL && call->bootstrap) {
		const gchar *key = clawt_web_member(clawt_web_root(reply),
		                                    "recovery_key", NULL);

		if (key != NULL)
			explicit_bzero((gchar *)key, strlen(key));
	}

	g_rc_box_release_full(call, web_call_clear);
}

static gboolean
on_call_waited(gpointer user_data)
{
	WebCall *call = user_data;
	g_autoptr(HtmxDiv) card = NULL;
	HtmxElement *body;

	g_clear_pointer(&call->timer, g_source_unref);

	if (call->done)
		return G_SOURCE_REMOVE;

	card = clawt_web_card(call->bootstrap ? "Cross-signing"
	                                      : "Start a verification", NULL);
	body = clawt_web_card_body(card);
	clawt_web_add(body, clawt_web_notice(
		call->bootstrap
			? "No answer yet. Do not bootstrap again, and do not reset: "
			  "the agent may still be setting cross-signing up. Check "
			  "\"Where is its recovery key?\" in a minute -- a key that "
			  "arrives late is still kept."
			: "No answer yet; the agent may still be asking. Look in "
			  "Decisions for the verification.", "warn"));

	call->done = TRUE;
	{
		HtmxResponse *final = result_page(call->app, call->request,
		                                  call->integration,
		                                  HTMX_ELEMENT(card), FALSE);

		htmx_response_complete(call->deferred, final);
		g_object_unref(final);
	}

	/*
	 * And the request goes: nothing waits on the daemon any more, and
	 * the form -- a bootstrap's password -- is let go of now, not
	 * whenever a daemon that never answers gets round to it.
	 */
	web_call_let_go(call);
	g_cancellable_cancel(call->cancellable);

	return G_SOURCE_REMOVE;
}

/*
 * Sends @payload as @kind and answers the page when the daemon does --
 * without waiting in this handler, so the web server's loop keeps
 * serving every other page meanwhile.
 */
static HtmxResponse *
deferred_call(ClawtWebApp *app, HtmxRequest *request, const gchar *integration,
              const gchar *kind, JsonNode *payload, gboolean bootstrap)
{
	WebCall *call = g_rc_box_new0(WebCall);
	HtmxResponse *deferred = htmx_response_new_deferred();

	call->app = g_object_ref(app);
	call->request = g_object_ref(request);
	call->deferred = g_object_ref(deferred);
	call->integration = g_strdup(integration);
	call->bootstrap = bootstrap;
	call->cancellable = g_cancellable_new();

	/* the timer's hold, released when its source goes */
	call->timer = g_timeout_source_new(web_wait_ms);
	g_source_set_callback(call->timer, on_call_waited,
	                      g_rc_box_acquire(call),
	                      (GDestroyNotify)web_call_release);
	g_source_attach(call->timer, g_main_context_get_thread_default());

	/*
	 * With an end of its own as well: a minute past the page's, so the
	 * request cannot outlive the page even if the timer above were lost.
	 */
	clawt_client_request_async_full(clawt_web_app_get_client(app), kind,
	                                payload, web_wait_ms / 1000 + 60,
	                                call->cancellable, on_call_answered,
	                                call);

	return deferred;
}

static HtmxResponse *
on_start(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	ClawtWebApp *app = user_data;
	g_autofree gchar *name = clawt_web_param(params, "integration");
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
	const gchar *device = clawt_web_form_value(request, "device");

	clawt_web_payload_set(payload, "agent",
	                      clawt_web_form_value(request, "agent"));
	clawt_web_payload_set(payload, "user",
	                      clawt_web_form_value(request, "user"));
	if (device != NULL && *device != '\0')
		clawt_web_payload_set(payload, "device", device);

	return deferred_call(app, request, name, "matrix.verify.start",
	                     clawt_web_payload_take(g_steal_pointer(&payload)),
	                     FALSE);
}

static HtmxResponse *
on_bootstrap(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	ClawtWebApp *app = user_data;
	g_autofree gchar *name = clawt_web_param(params, "integration");
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();

	clawt_web_payload_set(payload, "agent",
	                      clawt_web_form_value(request, "agent"));
	clawt_web_payload_set(payload, "password",
	                      clawt_web_form_value(request, "password"));
	if (clawt_web_form_flag(request, "reset"))
		clawt_web_payload_set_bool(payload, "reset", TRUE);
	if (clawt_web_form_flag(request, "abandon_late"))
		clawt_web_payload_set_bool(payload, "abandon_late", TRUE);

	return deferred_call(app, request, name, "matrix.verify.bootstrap",
	                     clawt_web_payload_take(g_steal_pointer(&payload)),
	                     TRUE);
}

static HtmxResponse *
on_status(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	ClawtWebApp *app = user_data;
	g_autofree gchar *name = clawt_web_param(params, "integration");
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(HtmxDiv) card = clawt_web_card("Recovery key", NULL);
	HtmxElement *body = clawt_web_card_body(card);
	JsonObject *root;

	clawt_web_payload_set(payload, "agent",
	                      clawt_web_form_value(request, "agent"));
	reply = clawt_web_app_call(app, "matrix.verify.status",
		clawt_web_payload_take(g_steal_pointer(&payload)));

	if (reply == NULL) {
		clawt_web_add(body, clawt_web_notice(clawt_web_app_last_error(app),
		                                     "bad"));
		return result_page(app, request, name, HTMX_ELEMENT(card), FALSE);
	}

	root = clawt_web_root(reply);

	/* The path only: the daemon never sends the key a second time. */
	if (clawt_web_member_bool(root, "recovery_key_saved", FALSE)) {
		g_autofree gchar *where = g_strdup_printf("Kept at %s",
			clawt_web_member(root, "recovery_key_file", "?"));

		clawt_web_add(body, clawt_web_text(where, "mono"));
	} else {
		clawt_web_add(body, clawt_web_text(
			"None kept yet: bootstrap cross-signing to make one.", NULL));
	}

	if (!clawt_web_member_bool(root, "can_verify", FALSE))
		clawt_web_add(body, clawt_web_notice(
			clawt_web_member_bool(root, "linked", FALSE)
			? "This agent has no encrypted Matrix channel: it needs "
			  "libreclaw built with MATRIX_GLIB=1 and encryption on."
			: "This agent is not running.", "warn"));

	return result_page(app, request, name, HTMX_ELEMENT(card), FALSE);
}

void
clawt_web_register_matrix_verify(HtmxRouter *router, ClawtWebApp *app)
{
	htmx_router_post(router,
	                 "/settings/integrations/:integration/matrix-verify/start",
	                 on_start, app);
	htmx_router_post(router,
	                 "/settings/integrations/:integration/matrix-verify/"
	                 "bootstrap", on_bootstrap, app);
	htmx_router_post(router,
	                 "/settings/integrations/:integration/matrix-verify/status",
	                 on_status, app);
}
