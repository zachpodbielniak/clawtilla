/*
 * clawt-speech-mock.c - A speech service for tests that needs no model
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Answers as an OpenAI-compatible service does on a loopback port of the
 * kernel's choosing.  Whatever it is asked to write down is the sentence
 * it was started with; whatever it is asked to say is a tone (880 Hz).
 * It says what it was asked, one line each, on stdout:
 *
 *   PORT <port>
 *   HEARD <bytes>       it was given sound to write down
 *   SAID <text>         and text to say
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#define RATE    (24000)
#define SECONDS (2)

static const gchar *sentence;

static void
le32(GByteArray *out, guint32 value)
{
	value = GUINT32_TO_LE(value);
	g_byte_array_append(out, (const guint8 *)&value, 4);
}

static void
le16(GByteArray *out, guint16 value)
{
	value = GUINT16_TO_LE(value);
	g_byte_array_append(out, (const guint8 *)&value, 2);
}

/* A WAV file of the tone. */
static GByteArray *
tone(void)
{
	GByteArray *wav = g_byte_array_new();
	guint i;

	g_byte_array_append(wav, (const guint8 *)"RIFF", 4);
	le32(wav, 36 + RATE * SECONDS * 2);
	g_byte_array_append(wav, (const guint8 *)"WAVEfmt ", 8);
	le32(wav, 16);
	le16(wav, 1);
	le16(wav, 1);
	le32(wav, RATE);
	le32(wav, RATE * 2);
	le16(wav, 2);
	le16(wav, 16);
	g_byte_array_append(wav, (const guint8 *)"data", 4);
	le32(wav, RATE * SECONDS * 2);
	for (i = 0; i < RATE * SECONDS; i++)
		le16(wav, (guint16)(gint16)(9000.0 *
			sin(2.0 * G_PI * 880.0 * i / RATE)));
	return wav;
}

static void
answer(SoupServerMessage *message, const gchar *type, gconstpointer data,
       gsize length)
{
	soup_server_message_set_status(message, SOUP_STATUS_OK, NULL);
	soup_server_message_set_response(message, type, SOUP_MEMORY_COPY, data,
	                                 length);
}

static void
on_request(SoupServer *server, SoupServerMessage *message, const char *path,
           GHashTable *query, gpointer user_data)
{
	SoupMessageBody *body = soup_server_message_get_request_body(message);

	(void)server;
	(void)query;
	(void)user_data;
	if (g_str_has_suffix(path, "/audio/transcriptions")) {
		g_autofree gchar *json = g_strdup_printf("{\"text\":\"%s\"}",
		                                         sentence);

		g_print("HEARD %" G_GOFFSET_FORMAT "\n", body->length);
		answer(message, "application/json", json, strlen(json));
	} else if (g_str_has_suffix(path, "/audio/speech")) {
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autoptr(GBytes) bytes = soup_message_body_flatten(body);
		g_autoptr(GByteArray) wav = tone();
		gsize length;
		const gchar *data = g_bytes_get_data(bytes, &length);

		if (json_parser_load_from_data(parser, data, (gssize)length, NULL))
			g_print("SAID %s\n", json_object_get_string_member_with_default(
				json_node_get_object(json_parser_get_root(parser)), "input",
				""));
		answer(message, "audio/wav", wav->data, wav->len);
	} else {
		soup_server_message_set_status(message, SOUP_STATUS_NOT_FOUND, NULL);
	}
	fflush(stdout);
}

gint
main(gint argc, gchar **argv)
{
	g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
	g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
	g_autoptr(GError) error = NULL;
	GSList *uris;

	if (argc != 2 || argv[1][0] == '-') {
		g_print("Usage: clawt-speech-mock SENTENCE\n\n"
		        "Example:\n  clawt-speech-mock 'good morning'\n\n"
		        "AGPL-3.0-or-later\n");
		return argc == 2 ? 0 : 2;
	}
	sentence = argv[1];
	soup_server_add_handler(server, NULL, on_request, NULL, NULL);
	if (!soup_server_listen_local(server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY,
	                              &error)) {
		g_printerr("clawt-speech-mock: %s\n", error->message);
		return 1;
	}
	uris = soup_server_get_uris(server);
	g_print("PORT %d\n", g_uri_get_port(uris->data));
	fflush(stdout);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	g_main_loop_run(loop);
	return 0;
}
