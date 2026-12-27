/*
 * clawt-call-speech.c - What hears a caller, and what speaks to them
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <ai-glib.h>
#include <string.h>

#include "call/clawt-call-speech.h"

/*
 * How often an utterance still being spoken is sent to a server that takes
 * whole ones.  Talking over the agent takes effect once there are words, so
 * without this it would wait for the end of the sentence.
 */
#define PARTIAL_MS (700)

static const gchar *
text_of(JsonObject *from, const gchar *name)
{
	const gchar *text = json_object_get_string_member_with_default(from, name,
		NULL);

	return text != NULL && *text != '\0' ? text : NULL;
}

static ClawtCallService
service_of(JsonObject *from)
{
	gint value = CLAWT_CALL_SERVICE_NONE;

	if (!clawt_enum_from_nick(CLAWT_TYPE_CALL_SERVICE,
	                          text_of(from, "service"), &value))
		return CLAWT_CALL_SERVICE_NONE;
	return value;
}

static void
set_if(GObject *object, const gchar *property, const gchar *value)
{
	if (value != NULL)
		g_object_set(object, property, value, NULL);
}

gboolean
clawt_call_speech_check(ClawtCallService service, gboolean speaks,
                        const gchar *url, const gchar *model, GError **error)
{
	const gchar *section = speaks ? "calls.speak" : "calls.hear";
	g_autoptr(GUri) uri = NULL;
	const gchar *scheme;
	gboolean ws = service == CLAWT_CALL_SERVICE_STREAM && !speaks;

	switch (service) {
	case CLAWT_CALL_SERVICE_NONE:
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		            "nothing is set to %s: choose %s.service "
		            "(docs/calls.org)", speaks ? "speak" : "hear a caller",
		            section);
		return FALSE;
	case CLAWT_CALL_SERVICE_LOCAL:
		if (model == NULL || *model == '\0') {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "%s.service is local, which needs %s.model: a "
			            "model's directory, or its name from `clawtilla "
			            "call models`", section, section);
			return FALSE;
		}
		return TRUE;
	case CLAWT_CALL_SERVICE_XAI:
		/* Its address is known; one that is set still has to be one. */
		if (url == NULL || *url == '\0')
			return TRUE;
		ws = !speaks;
		break;
	case CLAWT_CALL_SERVICE_OPENAI:
	case CLAWT_CALL_SERVICE_STREAM:
		break;
	}

	if (url != NULL && *url != '\0')
		uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	scheme = uri != NULL ? g_uri_get_scheme(uri) : NULL;
	if (uri == NULL || g_uri_get_host(uri) == NULL ||
	    *g_uri_get_host(uri) == '\0' ||
	    (ws ? g_strcmp0(scheme, "ws") != 0 && g_strcmp0(scheme, "wss") != 0
	        : g_strcmp0(scheme, "http") != 0 &&
	          g_strcmp0(scheme, "https") != 0)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s.url has to be the service's %s address",
		            section, ws ? "ws:// or wss://" : "http:// or https://");
		return FALSE;
	}
	return TRUE;
}

gchar *
clawt_call_speech_leaves(ClawtCallService service, const gchar *url)
{
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GInetAddress) address = NULL;
	const gchar *host;

	if (service == CLAWT_CALL_SERVICE_NONE ||
	    service == CLAWT_CALL_SERVICE_LOCAL)
		return NULL;
	if (service == CLAWT_CALL_SERVICE_XAI && (url == NULL || *url == '\0'))
		url = AI_XAI_TTS_URL;
	uri = url != NULL ? g_uri_parse(url, G_URI_FLAGS_NONE, NULL) : NULL;
	host = uri != NULL ? g_uri_get_host(uri) : NULL;
	if (host == NULL)
		return NULL;
	address = g_inet_address_new_from_string(host);
	if (g_ascii_strcasecmp(host, "localhost") == 0 ||
	    (address != NULL && g_inet_address_get_is_loopback(address)))
		return NULL;
	return g_strdup(host);
}

gchar *
clawt_call_speech_address(const gchar *url, gboolean speaks)
{
	g_autofree gchar *base = NULL;

	g_return_val_if_fail(url != NULL, NULL);

	base = g_strdup(url);
	while (g_str_has_suffix(base, "/"))
		base[strlen(base) - 1] = '\0';
	if (!g_str_has_suffix(base, "/v1"))
		return g_strdup(url);
	return g_strconcat(base, speaks ? "/audio/speech"
	                                : "/audio/transcriptions", NULL);
}

/* Refused before a service object is made of it. */
static gboolean
check_member(JsonObject *from, gboolean speaks, GError **error)
{
	return clawt_call_speech_check(service_of(from), speaks,
	                               text_of(from, "url"),
	                               text_of(from, "model"), error);
}

GObject *
clawt_call_speech_new_recognizer(JsonObject *hear, GError **error)
{
	const gchar *url;
	const gchar *model;
	GObject *made = NULL;

	g_return_val_if_fail(hear != NULL, NULL);

	if (!check_member(hear, FALSE, error))
		return NULL;
	url = text_of(hear, "url");
	model = text_of(hear, "model");

	switch (service_of(hear)) {
	case CLAWT_CALL_SERVICE_LOCAL: {
		AiSherpaRecognizer *local = ai_sherpa_recognizer_new(model, error);

		if (local == NULL)
			return NULL;
		made = G_OBJECT(local);
		break;
	}
	case CLAWT_CALL_SERVICE_OPENAI: {
		g_autofree gchar *address = clawt_call_speech_address(url, FALSE);

		made = G_OBJECT(ai_http_recognizer_new(address));
		set_if(made, "model", model);
		g_object_set(made, "partial-interval-ms", PARTIAL_MS, NULL);
		break;
	}
	case CLAWT_CALL_SERVICE_STREAM:
		made = G_OBJECT(ai_websocket_recognizer_new(url));
		break;
	case CLAWT_CALL_SERVICE_XAI:
		made = G_OBJECT(ai_websocket_recognizer_new(
			url != NULL ? url : AI_XAI_STT_URL));
		g_object_set(made, "protocol", AI_SPEECH_PROTOCOL_XAI, NULL);
		break;
	case CLAWT_CALL_SERVICE_NONE:
		g_return_val_if_reached(NULL);
	}

	set_if(made, "language", text_of(hear, "language"));
	if (service_of(hear) != CLAWT_CALL_SERVICE_LOCAL)
		set_if(made, "api-key", text_of(hear, "key"));
	return made;
}

GObject *
clawt_call_speech_new_synthesizer(JsonObject *speak, GError **error)
{
	const gchar *url;
	const gchar *model;
	const gchar *voice;
	gdouble speed;
	GObject *made = NULL;

	g_return_val_if_fail(speak != NULL, NULL);

	if (!check_member(speak, TRUE, error))
		return NULL;
	url = text_of(speak, "url");
	model = text_of(speak, "model");
	voice = text_of(speak, "voice");
	speed = json_object_get_double_member_with_default(speak, "speed", 1.0);

	switch (service_of(speak)) {
	case CLAWT_CALL_SERVICE_LOCAL: {
		AiSherpaSynthesizer *local = ai_sherpa_synthesizer_new(model, error);

		if (local == NULL)
			return NULL;
		made = G_OBJECT(local);
		/* A model on disk numbers its voices. */
		if (voice != NULL) {
			guint64 number = 0;

			if (!g_ascii_string_to_unsigned(voice, 10, 0, 100000,
			                                &number, NULL)) {
				g_set_error(error, CLAWT_ERROR,
				            CLAWT_ERROR_INVALID_ARGUMENT,
				            "\"%s\" is not a voice of a local model: "
				            "they are numbers, from 0", voice);
				g_object_unref(made);
				return NULL;
			}
			g_object_set(made, "speaker", (guint)number, NULL);
		}
		break;
	}
	case CLAWT_CALL_SERVICE_OPENAI:
	case CLAWT_CALL_SERVICE_STREAM:
	case CLAWT_CALL_SERVICE_XAI: {
		gint64 rate = json_object_get_int_member_with_default(speak, "rate",
			0);
		g_autofree gchar *address =
			service_of(speak) == CLAWT_CALL_SERVICE_OPENAI
				? clawt_call_speech_address(url, TRUE)
				: g_strdup(url != NULL ? url : AI_XAI_TTS_URL);

		made = G_OBJECT(ai_http_synthesizer_new(address));
		if (service_of(speak) == CLAWT_CALL_SERVICE_OPENAI)
			g_object_set(made, "protocol", AI_SPEECH_PROTOCOL_OPENAI, NULL);
		else if (service_of(speak) == CLAWT_CALL_SERVICE_XAI)
			g_object_set(made, "protocol", AI_SPEECH_PROTOCOL_XAI, NULL);
		set_if(made, "model", model);
		set_if(made, "voice", voice);
		set_if(made, "api-key", text_of(speak, "key"));
		if (rate > 0)
			g_object_set(made, "sample-rate", (guint)rate, NULL);
		break;
	}
	case CLAWT_CALL_SERVICE_NONE:
		g_return_val_if_reached(NULL);
	}

	set_if(made, "language", text_of(speak, "language"));
	if (speed > 0)
		g_object_set(made, "speed", speed, NULL);
	return made;
}

gchar *
clawt_call_speech_dup_slow_advice(JsonObject *speak)
{
	const gchar *service;
	const gchar *model;

	g_return_val_if_fail(speak != NULL, NULL);

	service = json_object_get_string_member_with_default(speak, "service",
	                                                     "");
	model = json_object_get_string_member_with_default(speak, "model", "");
	if (g_strcmp0(service, "local") != 0)
		return g_strdup("the service in calls.speak is slow to answer; "
		                "look at it, or use another");
	/* The quick one already: it is the machine. */
	if (strstr(model, "piper") != NULL)
		return g_strdup("the daemon's machine is too busy, or too slow, for "
		                "a voice of its own; set calls.speak.service to "
		                "another");
	return g_strdup("a Piper voice is much quicker: calls.speak.model: "
	                "vits-piper-en_US-amy-low");
}
