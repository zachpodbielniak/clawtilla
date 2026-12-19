/*
 * test-web-verify-prompt.c - The web client's Matrix verification prompt
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #716.  A verification card's emoji used to reach the browser
 * only as a line of its question on the Decisions page.  Every page now
 * carries a slot that asks /verify/prompt on the `verify` event, and the
 * answer is a dialog: the seven emoji with their names, the numbers, and
 * only the answers the card offers.  A fake daemon on its own thread
 * plays decision.list and records decision.answer, so these check the
 * dialog's fragment as a browser would get it:
 *
 *   - drawn from the card, with every peer string escaped;
 *   - an offered answer goes to the daemon as decision.answer, and one
 *     not on offer never leaves this process;
 *   - a settled card closes its prompt saying how it ended;
 *   - a prompt the person closed is not drawn again for that flow;
 *   - the routes answer later (deferred), never waiting in the handler.
 *
 * The page's sources are included, as test-web-matrix-verify does.
 */

#include "clawtilla.h"

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

#include "../clients/web/web-app.c"
#include "../clients/web/web-files.c"
#include "../clients/web/web-ui.c"
#include "../clients/web/web-style.c"
#include "../clients/web/web-verify-prompt.c"

/* The page frame's helpers web-fleet.c keeps; nothing here draws one. */
HtmxElement *
clawt_web_sidebar(ClawtWebApp *app, const gchar *selected, ClawtPage view,
                  const ClawtWebLook *look)
{
	(void)app;
	(void)selected;
	(void)view;
	(void)look;
	return HTMX_ELEMENT(htmx_div_new());
}

HtmxElement *
clawt_web_topbar(ClawtWebApp *app, const gchar *agent_id, ClawtPage view)
{
	(void)app;
	(void)agent_id;
	(void)view;
	return HTMX_ELEMENT(htmx_div_new());
}

const gchar *
clawt_web_form_value(HtmxRequest *request, const gchar *name)
{
	(void)request;
	(void)name;
	return NULL;
}

gboolean
clawt_web_form_flag(HtmxRequest *request, const gchar *name)
{
	(void)request;
	(void)name;
	return FALSE;
}

gchar *
clawt_web_param(GHashTable *params, const gchar *name)
{
	return g_strdup(params != NULL ? g_hash_table_lookup(params, name)
	                               : NULL);
}

#define TOKEN "0c8e7a52-1d3f-4b6a-9f2e-5a7b3c9d1e04"

/* A card at `sas`, with a hostile peer id and a hostile emoji name. */
static const gchar *const SAS_LIST =
	"{\"decisions\":[{\"id\":\"mxv-716\",\"agent\":\"chief\","
	"\"kind\":\"matrix_verification\",\"question\":\"Matrix device "
	"verification\",\"options\":[\"Match\",\"Does not match\",\"Cancel\"],"
	"\"urgent\":true,\"verification\":{\"id\":\"flow-716\",\"state\":\"sas\","
	"\"other_user\":\"@x <b>bold</b>&:evil\",\"other_device\":\"DEV1\","
	"\"we_started\":true,\"decimals\":[1234,5678,9012],\"emoji\":["
	"{\"symbol\":\"\xf0\x9f\x90\xb6\",\"name\":\"Dog\"},"
	"{\"symbol\":\"\xf0\x9f\x9a\x80\",\"name\":\"<img src=x onerror=1>\"},"
	"{\"symbol\":\"\xf0\x9f\x8e\xb8\",\"name\":\"Guitar\"},"
	"{\"symbol\":\"\xf0\x9f\x8c\xb5\",\"name\":\"Cactus\"},"
	"{\"symbol\":\"\xf0\x9f\x94\x91\",\"name\":\"Key\"},"
	"{\"symbol\":\"\xf0\x9f\x90\xa7\",\"name\":\"Penguin\"},"
	"{\"symbol\":\"\xf0\x9f\x8e\x81\",\"name\":\"Gift\"}]}}]}";

static const gchar *const EMPTY_LIST = "{\"decisions\":[]}";

/* ── A daemon that plays decision.list ───────────────────────────── */

typedef struct {
	GSocketListener *listener;
	GMutex           lock;
	gchar           *list_json;    /* what decision.list answers */
	gchar           *answered;     /* the last decision.answer's payload */
	guint            answers;
} FakeDaemon;

static void
write_reply(GSocketConnection *connection, JsonNode *request,
            const gchar *payload_json)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *line = NULL;

	g_assert_true(json_parser_load_from_data(parser, payload_json, -1, NULL));
	reply = clawt_ipc_response_new(request,
		json_node_copy(json_parser_get_root(parser)));
	line = clawt_ipc_frame_to_line(reply);
	g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(connection)), line,
		strlen(line), NULL, NULL, NULL);
}

static gpointer
fake_thread(gpointer data)
{
	FakeDaemon *fake = data;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GDataInputStream) input = NULL;
	gchar *line;

	connection = g_socket_listener_accept(fake->listener, NULL, NULL, NULL);
	if (connection == NULL)
		return NULL;

	input = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));

	while ((line = g_data_input_stream_read_line(input, NULL, NULL,
	                                             NULL)) != NULL) {
		g_autoptr(JsonNode) frame = clawt_ipc_frame_from_line(line, NULL);
		const gchar *kind = (frame != NULL)
			? clawt_ipc_frame_get_kind(frame) : NULL;

		g_free(line);

		if (frame == NULL)
			continue;

		if (g_strcmp0(kind, "decision.list") == 0) {
			g_autofree gchar *list = NULL;

			g_mutex_lock(&fake->lock);
			list = g_strdup(fake->list_json);
			g_mutex_unlock(&fake->lock);
			write_reply(connection, frame, list);
		} else if (g_strcmp0(kind, "decision.answer") == 0) {
			JsonNode *payload = json_object_get_member(
				json_node_get_object(frame), "payload");

			g_mutex_lock(&fake->lock);
			g_free(fake->answered);
			fake->answered = json_to_string(payload, FALSE);
			fake->answers++;
			g_mutex_unlock(&fake->lock);
			write_reply(connection, frame, "{}");
		} else {
			write_reply(connection, frame, "{}");
		}
	}

	return NULL;
}

typedef struct {
	gchar        *dir;
	gchar        *path;
	FakeDaemon    fake;
	GThread      *thread;
	GMainContext *context;
	ClawtClient  *client;
	ClawtWebApp  *app;
} Fixture;

static void
fixture_setup(Fixture *fixture, const gchar *list_json)
{
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-web-vp-XXXXXX", NULL);
	fixture->path = g_build_filename(fixture->dir, "daemon.sock", NULL);
	g_mutex_init(&fixture->fake.lock);
	fixture->fake.list_json = g_strdup(list_json);
	fixture->fake.listener = g_socket_listener_new();
	address = g_unix_socket_address_new(fixture->path);
	g_assert_true(g_socket_listener_add_address(fixture->fake.listener,
		address, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
		&error));
	g_assert_no_error(error);
	fixture->thread = g_thread_new("fake-daemon", fake_thread, &fixture->fake);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->client = clawt_client_new(fixture->path);
	clawt_client_set_auto_reconnect(fixture->client, FALSE);
	g_assert_true(clawt_client_connect(fixture->client, &error));
	g_assert_no_error(error);
	fixture->app = clawt_web_app_new(fixture->client);
}

static void
fixture_teardown(Fixture *fixture)
{
	g_clear_object(&fixture->app);
	if (fixture->client != NULL)
		clawt_client_disconnect(fixture->client);
	g_clear_object(&fixture->client);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);

	g_socket_listener_close(fixture->fake.listener);
	g_thread_join(fixture->thread);
	g_clear_object(&fixture->fake.listener);
	g_free(fixture->fake.list_json);
	g_free(fixture->fake.answered);
	g_mutex_clear(&fixture->fake.lock);

	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->path);
}

static void
set_list(Fixture *fixture, const gchar *list_json)
{
	g_mutex_lock(&fixture->fake.lock);
	g_free(fixture->fake.list_json);
	fixture->fake.list_json = g_strdup(list_json);
	g_mutex_unlock(&fixture->fake.lock);
}

typedef struct {
	gboolean  done;
	gchar    *content;
} Final;

static void
on_final(HtmxResponse *deferred, HtmxResponse *response, gpointer user_data)
{
	Final *final = user_data;

	(void)deferred;
	final->done = TRUE;
	final->content = g_strdup(htmx_response_get_content(response));
}

/*
 * The fragment a deferred route answered with, once the daemon has
 * answered.  It must not be complete on return: the handler did not
 * wait.
 */
static gchar *
fragment_of(Fixture *fixture, HtmxResponse *response, gboolean deferred)
{
	Final final = { FALSE, NULL };
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	g_assert_cmpint(htmx_response_is_deferred(response), ==, deferred);

	g_assert_false(htmx_response_is_completed(response));
	htmx_response_on_complete(response, on_final, &final, NULL);

	while (!final.done && g_get_monotonic_time() < deadline) {
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(1000);
	}

	g_object_unref(response);
	g_assert_true(final.done);

	return final.content;
}

static gchar *
ask_slot(Fixture *fixture)
{
	return fragment_of(fixture, verify_prompt_get(fixture->app, TOKEN), TRUE);
}

static guint
count(const gchar *haystack, const gchar *needle)
{
	guint n = 0;

	while ((haystack = strstr(haystack, needle)) != NULL) {
		n++;
		haystack += strlen(needle);
	}

	return n;
}

/*
 * The emoji, large, each with its name; the three numbers; the slot's
 * own id so the swap lands; only Match, Does not match and Cancel; and
 * every peer string escaped -- a user id carrying <b> and an emoji name
 * carrying an <img> are text in the page, not elements.
 */
static void
test_the_dialog_draws_the_card(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *html = NULL;

	fixture_setup(&fixture, SAS_LIST);
	html = ask_slot(&fixture);

	g_assert_nonnull(strstr(html, "id=\"verify-prompt\""));
	g_assert_nonnull(strstr(html, "<dialog"));
	g_assert_cmpuint(count(html, "class=\"verify-emoji-cell\""), ==, 7);
	g_assert_nonnull(strstr(html, "\xf0\x9f\x90\xa7"));
	g_assert_nonnull(strstr(html, "Penguin"));
	g_assert_nonnull(strstr(html, "1234 5678 9012"));

	g_assert_null(strstr(html, "<b>bold"));
	g_assert_nonnull(strstr(html, "&lt;b&gt;bold&lt;/b&gt;&amp;:evil"));
	g_assert_null(strstr(html, "<img"));
	g_assert_nonnull(strstr(html, "&lt;img src=x onerror=1&gt;"));

	g_assert_nonnull(strstr(html, "value=\"match\""));
	g_assert_nonnull(strstr(html, "value=\"mismatch\""));
	g_assert_nonnull(strstr(html, "value=\"cancel\""));
	g_assert_null(strstr(html, "value=\"accept\""));
	g_assert_nonnull(strstr(html, "/verify/prompt/answer"));

	g_free(html);
	html = NULL;

	/* asked again with nothing new: the same prompt, still drawn */
	html = ask_slot(&fixture);
	g_assert_cmpuint(count(html, "class=\"verify-emoji-cell\""), ==, 7);

	fixture_teardown(&fixture);
}

/*
 * Match goes to the daemon as decision.answer for that card; Accept,
 * which this card does not offer, is refused here and never sent.
 */
static void
test_answering_through_the_dialog(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *html = NULL;
	g_autofree gchar *refused = NULL;
	HtmxResponse *response;
	guint before;

	fixture_setup(&fixture, SAS_LIST);
	html = ask_slot(&fixture);
	g_free(html);
	html = NULL;

	before = fixture.fake.answers;
	response = verify_prompt_answer(fixture.app, TOKEN, "mxv-716", "accept");
	g_assert_false(htmx_response_is_deferred(response));
	refused = g_strdup(htmx_response_get_content(response));
	g_object_unref(response);
	g_assert_nonnull(strstr(refused, "not on offer"));
	g_assert_cmpuint(fixture.fake.answers, ==, before);

	html = fragment_of(&fixture, verify_prompt_answer(fixture.app, TOKEN,
		"mxv-716", "match"), TRUE);
	g_mutex_lock(&fixture.fake.lock);
	g_assert_cmpuint(fixture.fake.answers, ==, before + 1);
	g_assert_nonnull(strstr(fixture.fake.answered, "\"decision\":\"mxv-716\""));
	g_assert_nonnull(strstr(fixture.fake.answered, "\"answer\":\"match\""));
	g_mutex_unlock(&fixture.fake.lock);
	g_assert_nonnull(strstr(html, "id=\"verify-prompt\""));

	fixture_teardown(&fixture);
}

/*
 * The card settles: the event says "verified", the listing no longer has
 * it, and the prompt closes saying so -- the emoji gone, the outcome in
 * their place.  Asked again, the outcome has been said and the slot is
 * empty.
 */
static void
test_a_settled_card_closes_saying_how(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtEvent) settled = NULL;
	g_autofree gchar *html = NULL;

	fixture_setup(&fixture, SAS_LIST);
	html = ask_slot(&fixture);
	g_free(html);

	settled = clawt_event_new("decision.settled", "chief");
	clawt_event_set_detail(settled, "decision", "mxv-716");
	clawt_event_set_detail(settled, "answer", "verified");
	g_assert_true(note_verify_event(fixture.app, settled,
	                                "decision.settled"));
	set_list(&fixture, EMPTY_LIST);

	html = ask_slot(&fixture);
	g_assert_nonnull(strstr(html, "Verified."));
	g_assert_null(strstr(html, "verify-emoji-cell"));
	g_assert_null(strstr(html, "/verify/prompt/answer"));
	g_free(html);

	html = ask_slot(&fixture);
	g_assert_null(strstr(html, "<dialog"));

	fixture_teardown(&fixture);
}

/*
 * Closed without an answer: the card is republished (the listing still
 * has it) and the prompt is not drawn again on this page, nor its
 * outcome when it ends.
 */
static void
test_a_closed_prompt_stays_closed(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtEvent) settled = NULL;
	g_autofree gchar *html = NULL;
	HtmxResponse *response;

	fixture_setup(&fixture, SAS_LIST);
	html = ask_slot(&fixture);
	g_free(html);

	response = verify_prompt_dismiss(fixture.app, TOKEN, "mxv-716");
	g_assert_false(htmx_response_is_deferred(response));
	g_assert_null(strstr(htmx_response_get_content(response), "<dialog"));
	g_object_unref(response);

	html = ask_slot(&fixture);
	g_assert_null(strstr(html, "<dialog"));
	g_free(html);

	/* nor when it ends: a prompt the person closed says nothing after */
	settled = clawt_event_new("decision.settled", "chief");
	clawt_event_set_detail(settled, "decision", "mxv-716");
	clawt_event_set_detail(settled, "answer", "cancelled: m.user");
	g_assert_true(note_verify_event(fixture.app, settled,
	                                "decision.settled"));
	set_list(&fixture, EMPTY_LIST);
	html = ask_slot(&fixture);
	g_assert_null(strstr(html, "<dialog"));

	fixture_teardown(&fixture);
}

/*
 * Only a verification card's events go out as `verify`, and only a
 * token the page was drawn with names a page: anything else gets the
 * empty slot and adds nothing to the server's table.
 */
static void
test_events_and_tokens(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtEvent) other = clawt_event_new("decision.asked", "chief");
	g_autoptr(ClawtEvent) ours = clawt_event_new("decision.asked", "chief");
	g_autoptr(HtmxElement) slot = clawt_web_verify_slot_new(TOKEN);
	g_autofree gchar *slot_html = htmx_element_render(slot);
	HtmxResponse *response;

	fixture_setup(&fixture, SAS_LIST);
	clawt_event_set_detail(other, "decision", "d-1");
	clawt_event_set_detail(ours, "decision", "mxv-716");
	g_assert_false(note_verify_event(fixture.app, other, "decision.asked"));
	g_assert_true(note_verify_event(fixture.app, ours, "decision.asked"));

	g_assert_nonnull(strstr(slot_html, "hx-trigger=\"sse:verify\""));
	g_assert_nonnull(strstr(slot_html, "/verify/prompt?page=" TOKEN));

	response = verify_prompt_get(fixture.app, "../../not-a-token");
	g_assert_false(htmx_response_is_deferred(response));
	g_assert_null(strstr(htmx_response_get_content(response), "<dialog"));
	g_object_unref(response);
	g_assert_cmpuint(g_hash_table_size(verify_pages(fixture.app)), ==, 0);

	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/web-verify-prompt/dialog-draws-the-card",
		test_the_dialog_draws_the_card);
	g_test_add_func("/web-verify-prompt/answering-through-the-dialog",
		test_answering_through_the_dialog);
	g_test_add_func("/web-verify-prompt/settled-closes-saying-how",
		test_a_settled_card_closes_saying_how);
	g_test_add_func("/web-verify-prompt/closed-prompt-stays-closed",
		test_a_closed_prompt_stays_closed);
	g_test_add_func("/web-verify-prompt/events-and-tokens",
		test_events_and_tokens);

	return g_test_run();
}
