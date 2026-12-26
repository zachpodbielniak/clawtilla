/*
 * clawt-call-media.c - What a call's media connection carries
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <string.h>

#include "call/clawt-call-media.h"

/* What is in front of the samples, and in front of a JPEG. */
#define SOUND_HEAD (8)
#define PICTURE_HEAD (4)

struct _ClawtCallMediaReader {
	GByteArray *held;
	gsize       at;      /* how much of @held has been given out */
	gsize       skip;    /* what is left of a payload nobody wants */
	gboolean    broken;
};

static guint32
get_be32(const guint8 *from)
{
	guint32 value;

	memcpy(&value, from, sizeof value);
	return GUINT32_FROM_BE(value);
}

static void
put_be32(guint8 *to, guint32 value)
{
	value = GUINT32_TO_BE(value);
	memcpy(to, &value, sizeof value);
}

/* A frame of @kind with @head and then @tail in it. */
static GBytes *
frame_of(ClawtCallMediaKind kind, const void *head, gsize head_length,
         const void *tail, gsize tail_length)
{
	gsize length = CLAWT_CALL_MEDIA_HEADER_BYTES + head_length + tail_length;
	guint8 *data = g_malloc0(length);

	data[0] = (guint8)kind;
	put_be32(data + 4, (guint32)(head_length + tail_length));
	if (head_length > 0)
		memcpy(data + CLAWT_CALL_MEDIA_HEADER_BYTES, head, head_length);
	if (tail_length > 0)
		memcpy(data + CLAWT_CALL_MEDIA_HEADER_BYTES + head_length, tail,
		       tail_length);
	return g_bytes_new_take(data, length);
}

GBytes *
clawt_call_media_frame(ClawtCallMediaKind kind, const void *payload,
                       gsize length)
{
	return frame_of(kind, payload, length, NULL, 0);
}

GBytes *
clawt_call_media_sound(guint32 number, guint32 rate, GBytes *pcm)
{
	guint8 head[SOUND_HEAD];
	gconstpointer data;
	gsize length = 0;

	g_return_val_if_fail(pcm != NULL, NULL);

	data = g_bytes_get_data(pcm, &length);
	put_be32(head, number);
	put_be32(head + 4, rate);
	return frame_of(CLAWT_CALL_MEDIA_SOUND, head, sizeof head, data, length);
}

GBytes *
clawt_call_media_played(guint32 number)
{
	guint8 head[4];

	put_be32(head, number);
	return frame_of(CLAWT_CALL_MEDIA_PLAYED, head, sizeof head, NULL, 0);
}

GBytes *
clawt_call_media_picture(ClawtCallPicture source, GBytes *jpeg)
{
	guint8 head[PICTURE_HEAD] = { (guint8)source, 0, 0, 0 };
	gconstpointer data = NULL;
	gsize length = 0;

	if (jpeg != NULL)
		data = g_bytes_get_data(jpeg, &length);
	return frame_of(CLAWT_CALL_MEDIA_PICTURE, head, sizeof head, data, length);
}

GBytes *
clawt_call_media_json(ClawtCallMediaKind kind, JsonObject *object)
{
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	g_autofree gchar *text = NULL;

	g_return_val_if_fail(object != NULL, NULL);

	json_node_set_object(node, object);
	text = json_to_string(node, FALSE);
	return frame_of(kind, text, strlen(text), NULL, 0);
}

JsonObject *
clawt_call_media_parse_json(GBytes *payload)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	const gchar *text;
	gsize length = 0;
	JsonNode *root;

	g_return_val_if_fail(payload != NULL, NULL);

	text = g_bytes_get_data(payload, &length);
	if (text == NULL ||
	    !json_parser_load_from_data(parser, text, (gssize)length, NULL))
		return NULL;
	root = json_parser_get_root(parser);
	return root != NULL && JSON_NODE_HOLDS_OBJECT(root)
		? json_object_ref(json_node_get_object(root)) : NULL;
}

gboolean
clawt_call_media_parse_sound(GBytes *payload, guint32 *number, guint32 *rate,
                             GBytes **pcm)
{
	const guint8 *data;
	gsize length = 0;
	guint32 said;

	g_return_val_if_fail(payload != NULL, FALSE);

	data = g_bytes_get_data(payload, &length);
	/* Two bytes a sample: an odd one would shift every later sample. */
	if (length < SOUND_HEAD || (length - SOUND_HEAD) % 2 != 0)
		return FALSE;
	said = get_be32(data + 4);
	if (said < 8000 || said > 48000)
		return FALSE;
	*number = get_be32(data);
	*rate = said;
	*pcm = g_bytes_new_from_bytes(payload, SOUND_HEAD, length - SOUND_HEAD);
	return TRUE;
}

gboolean
clawt_call_media_parse_played(GBytes *payload, guint32 *number)
{
	const guint8 *data;
	gsize length = 0;

	g_return_val_if_fail(payload != NULL, FALSE);

	data = g_bytes_get_data(payload, &length);
	if (length != 4)
		return FALSE;
	*number = get_be32(data);
	return TRUE;
}

gboolean
clawt_call_media_parse_picture(GBytes *payload, ClawtCallPicture *source,
                               GBytes **jpeg)
{
	const guint8 *data;
	gsize length = 0;

	g_return_val_if_fail(payload != NULL, FALSE);

	data = g_bytes_get_data(payload, &length);
	if (length < PICTURE_HEAD ||
	    (data[0] != CLAWT_CALL_PICTURE_CAMERA &&
	     data[0] != CLAWT_CALL_PICTURE_SCREEN))
		return FALSE;
	if (length > PICTURE_HEAD &&
	    (length < PICTURE_HEAD + 4 || data[PICTURE_HEAD] != 0xff ||
	     data[PICTURE_HEAD + 1] != 0xd8 || data[PICTURE_HEAD + 2] != 0xff))
		return FALSE;
	*source = data[0];
	*jpeg = length > PICTURE_HEAD
		? g_bytes_new_from_bytes(payload, PICTURE_HEAD,
		                         length - PICTURE_HEAD)
		: NULL;
	return TRUE;
}

ClawtCallMediaReader *
clawt_call_media_reader_new(void)
{
	ClawtCallMediaReader *self = g_new0(ClawtCallMediaReader, 1);

	self->held = g_byte_array_new();
	return self;
}

void
clawt_call_media_reader_free(ClawtCallMediaReader *self)
{
	if (self == NULL)
		return;
	g_byte_array_unref(self->held);
	g_free(self);
}

void
clawt_call_media_reader_push(ClawtCallMediaReader *self, const void *data,
                             gsize length)
{
	gsize over;

	g_return_if_fail(self != NULL);

	if (self->broken)
		return;

	/* What was given out goes before more is taken in, once a push. */
	if (self->at > 0) {
		g_byte_array_remove_range(self->held, 0, (guint)self->at);
		self->at = 0;
	}

	/* A payload nobody wants is never kept. */
	over = MIN(self->skip, length);
	self->skip -= over;
	if (length > over)
		g_byte_array_append(self->held, (const guint8 *)data + over,
		                    (guint)(length - over));
}

gboolean
clawt_call_media_reader_next(ClawtCallMediaReader *self,
                             ClawtCallMediaKind *kind, GBytes **payload,
                             GError **error)
{
	g_return_val_if_fail(self != NULL, FALSE);

	while (!self->broken) {
		const guint8 *data = self->held->data + self->at;
		gsize have = self->held->len - self->at;
		gsize length;
		gsize most;

		if (have < CLAWT_CALL_MEDIA_HEADER_BYTES)
			return FALSE;

		length = get_be32(data + 4);
		most = data[0] == CLAWT_CALL_MEDIA_PICTURE ||
		       data[0] == CLAWT_CALL_MEDIA_NOTE
			? CLAWT_CALL_MEDIA_MAX_PICTURE : CLAWT_CALL_MEDIA_MAX_OTHER;
		if (data[0] == 0 || data[1] != 0 || data[2] != 0 || data[3] != 0 ||
		    length > most) {
			self->broken = TRUE;
			g_byte_array_set_size(self->held, 0);
			self->at = 0;
			if (length > most)
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
				            "a call media frame of %" G_GSIZE_FORMAT
				            " bytes is over the limit of %"
				            G_GSIZE_FORMAT, length, most);
			else
				g_set_error_literal(error, CLAWT_ERROR,
				                    CLAWT_ERROR_PROTOCOL,
				                    "this is not call media");
			return FALSE;
		}

		if (data[0] > CLAWT_CALL_MEDIA_NOTE) {
			gsize here = MIN(length, have - CLAWT_CALL_MEDIA_HEADER_BYTES);

			self->at += CLAWT_CALL_MEDIA_HEADER_BYTES + here;
			self->skip = length - here;
			if (self->skip > 0)
				return FALSE;
			continue;
		}

		if (have < CLAWT_CALL_MEDIA_HEADER_BYTES + length)
			return FALSE;

		*kind = data[0];
		*payload = g_bytes_new(data + CLAWT_CALL_MEDIA_HEADER_BYTES, length);
		self->at += CLAWT_CALL_MEDIA_HEADER_BYTES + length;
		return TRUE;
	}

	return FALSE;
}
