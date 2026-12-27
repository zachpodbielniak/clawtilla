/*
 * main.c - clawtilla-call: hears and speaks for an agent on a call
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawtillad starts one for each call and hands it two sockets.  All of it
 * is in ClawtCallEngine; what is here is a process, so that a speech
 * library that crashes ends one call and not every agent.
 */

#include <clawtilla.h>

#include <gio/gunixinputstream.h>
#include <glib-unix.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#define CALL_LICENSE \
	"clawtilla-call - part of clawtilla\n" \
	"Copyright (C) 2026\n" \
	"\n" \
	"This program is free software: you can redistribute it and/or modify\n" \
	"it under the terms of the GNU Affero General Public License as\n" \
	"published by the Free Software Foundation, either version 3 of the\n" \
	"License, or (at your option) any later version.\n" \
	"\n" \
	"This program is distributed in the hope that it will be useful,\n" \
	"but WITHOUT ANY WARRANTY; without even the implied warranty of\n" \
	"MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the\n" \
	"GNU Affero General Public License for more details.\n" \
	"\n" \
	"You should have received a copy of the GNU Affero General Public\n" \
	"License along with this program.  If not, see\n" \
	"<https://www.gnu.org/licenses/>.\n"

/* How long the goodbyes may take, and how often they are looked at. */
#define GOODBYE_MS (2000)
#define GOODBYE_LOOK_MS (20)

/* A model on disk may take a while to load the first time. */
#define CHECK_MS (45 * 1000)

static GMainLoop *loop;

typedef struct {
	GIOStream *notes;
	GIOStream *media;
	gint64     over_at;
} Lines;

static GIOStream *
line_from_fd(gint fd, const gchar *what)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GSocket) socket = g_socket_new_from_fd(fd, &error);

	if (socket == NULL) {
		g_printerr("clawtilla-call: %s is not a socket this can use (%s); "
		           "clawtillad starts this program\n", what,
		           error->message);
		return NULL;
	}
	return G_IO_STREAM(g_socket_connection_factory_create_connection(socket));
}

/* Until both ends have been told, or have stopped taking it in. */
static gboolean
on_look(gpointer user_data)
{
	Lines *lines = user_data;

	if ((g_io_stream_is_closed(lines->notes) &&
	     g_io_stream_is_closed(lines->media)) ||
	    g_get_monotonic_time() - lines->over_at > GOODBYE_MS * 1000) {
		g_main_loop_quit(loop);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void
on_ended(ClawtCallEngine *engine, const gchar *reason, gpointer user_data)
{
	Lines *lines = user_data;

	(void)engine;
	(void)reason;

	lines->over_at = g_get_monotonic_time();
	g_timeout_add(GOODBYE_LOOK_MS, on_look, lines);
}

static gboolean
on_signal(gpointer user_data)
{
	(void)user_data;
	g_main_loop_quit(loop);
	return G_SOURCE_REMOVE;
}

static gint
run_call(gint notes_fd, gint media_fd)
{
	Lines lines = { 0 };
	ClawtCallEngine *engine;

	lines.notes = line_from_fd(notes_fd, "--notes-fd");
	lines.media = lines.notes != NULL
		? line_from_fd(media_fd, "--media-fd") : NULL;
	if (lines.media == NULL) {
		g_clear_object(&lines.notes);
		return EXIT_FAILURE;
	}

	engine = clawt_call_engine_new(lines.notes, lines.media);
	g_signal_connect(engine, "ended", G_CALLBACK(on_ended), &lines);
	g_main_loop_run(loop);
	g_clear_object(&engine);
	g_clear_object(&lines.notes);
	g_clear_object(&lines.media);
	return EXIT_SUCCESS;
}

typedef struct {
	JsonObject *report;
	guint       waiting;
} Checks;

/* The last to come back says it all. */
static void
one_checked(Checks *checks)
{
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *text = NULL;

	if (--checks->waiting > 0)
		return;
	node = json_node_init_object(json_node_alloc(), checks->report);
	text = json_to_string(node, FALSE);
	g_print("%s\n", text);
	g_main_loop_quit(loop);
}

static void
on_checked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	static const gchar * const halves[] = { "hear", "speak" };
	g_autoptr(JsonObject) report = clawt_call_check_finish(result);
	Checks *checks = user_data;
	guint i;

	(void)source;

	for (i = 0; i < G_N_ELEMENTS(halves); i++)
		if (json_object_has_member(report, halves[i]))
			json_object_set_member(checks->report, halves[i],
				json_node_copy(json_object_get_member(report, halves[i])));
	one_checked(checks);
}

static void
on_realtime_checked(GObject *source, GAsyncResult *result,
                    gpointer user_data)
{
	Checks *checks = user_data;

	(void)source;

	json_object_set_object_member(checks->report, "realtime",
		clawt_call_realtime_check_finish(result));
	one_checked(checks);
}

/* The services to try come on standard input: a key is not an argument. */
static gint
run_check(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GInputStream) input =
		g_unix_input_stream_new(STDIN_FILENO, FALSE);
	g_autoptr(GError) error = NULL;
	JsonObject *root;
	Checks checks = { NULL, 0 };
	gboolean halves;

	if (!json_parser_load_from_stream(parser, input, NULL, &error) ||
	    json_parser_get_root(parser) == NULL ||
	    !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) {
		g_printerr("clawtilla-call: --check reads what to try as JSON on "
		           "its standard input; `clawtilla call check` does this\n");
		return 2;
	}
	root = json_node_get_object(json_parser_get_root(parser));
	halves = json_object_has_member(root, "hear") &&
	         json_object_has_member(root, "speak");
	if (!halves && !json_object_has_member(root, "realtime")) {
		g_printerr("clawtilla-call: --check needs hear and speak, or "
		           "realtime\n");
		return 2;
	}
	/* Counted before either starts: one can be over at once. */
	checks.report = json_object_new();
	checks.waiting = (halves ? 1 : 0) +
	                 (json_object_has_member(root, "realtime") ? 1 : 0);
	if (json_object_has_member(root, "realtime"))
		clawt_call_realtime_check_async(
			json_object_get_object_member(root, "realtime"), CHECK_MS,
			on_realtime_checked, &checks);
	if (halves)
		clawt_call_check_async(json_object_get_object_member(root, "hear"),
		                       json_object_get_object_member(root, "speak"),
		                       NULL, NULL, CHECK_MS, on_checked, &checks);
	g_main_loop_run(loop);
	json_object_unref(checks.report);
	return EXIT_SUCCESS;
}

gint
main(gint argc, gchar **argv)
{
	g_autoptr(GOptionContext) context = NULL;
	g_autoptr(GError) error = NULL;
	struct rlimit none = { 0, 0 };
	gint notes_fd = -1;
	gint media_fd = -1;
	gboolean check = FALSE;
	gboolean license = FALSE;
	gint status;
	GOptionEntry entries[] = {
		{ "notes-fd", 0, 0, G_OPTION_ARG_INT, &notes_fd,
		  "The socket the daemon writes its notes to", "FD" },
		{ "media-fd", 0, 0, G_OPTION_ARG_INT, &media_fd,
		  "The socket that carries the caller's sound and pictures", "FD" },
		{ "check", 0, 0, G_OPTION_ARG_NONE, &check,
		  "Try the speech services described on standard input", NULL },
		{ "license", 0, 0, G_OPTION_ARG_NONE, &license,
		  "Show the licence and exit", NULL },
		G_OPTION_ENTRY_NULL
	};

	context = g_option_context_new(NULL);
	g_option_context_set_summary(context,
		"Hears and speaks for an agent on a call.\n"
		"\n"
		"clawtillad starts one for each call; it is not meant to be run by "
		"hand.  `clawtilla call AGENT` makes a call.");
	g_option_context_set_description(context,
		"Examples:\n"
		"  clawtilla-call --notes-fd=3 --media-fd=4\n"
		"  clawtilla-call --check < services.json\n"
		"  clawtilla-call --license\n");
	g_option_context_add_main_entries(context, entries, NULL);
	if (!g_option_context_parse(context, &argc, &argv, &error)) {
		g_printerr("clawtilla-call: %s\n", error->message);
		return 2;
	}
	if (license) {
		fputs(CALL_LICENSE, stdout);
		return EXIT_SUCCESS;
	}
	if (!check && (notes_fd < 0 || media_fd < 0)) {
		g_printerr("clawtilla-call: clawtillad starts this program; to call "
		           "an agent, use `clawtilla call AGENT`\n");
		return 2;
	}

	/* It holds a speech service's key and a person's voice: no core file. */
	setrlimit(RLIMIT_CORE, &none);
	signal(SIGPIPE, SIG_IGN);
	loop = g_main_loop_new(NULL, FALSE);
	g_unix_signal_add(SIGTERM, on_signal, NULL);
	g_unix_signal_add(SIGINT, on_signal, NULL);
	status = check ? run_check() : run_call(notes_fd, media_fd);
	/*
	 * Not `return`: that runs the exit handlers of every library, and a
	 * local speech model's are run under its own thread, which is still
	 * making a sentence nobody waits for any more.  It took the program
	 * down as often as not when somebody hung up while the agent spoke
	 * (VENTURE #1073).
	 */
	fflush(NULL);
	_exit(status);
}
