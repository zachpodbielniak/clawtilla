/*
 * clawt-call-media.h - What a call's media connection carries
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Sound and pictures of a call go over a connection of their own, never
 * in the JSON event stream: 20 ms of speech every 20 ms is no event, and
 * base64 of it would be a third more.  Between a client and the call's
 * helper the bytes are frames of one shape (docs/ipc-protocol.org,
 * "Call media"):
 *
 *     kind (1 byte) | 0 0 0 | length (4 bytes, big endian) | payload
 *
 * The daemon passes them on without looking inside.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/* The number a `ready` frame carries as `format`. */
#define CLAWT_CALL_MEDIA_FORMAT (1)

/* The bytes in front of every payload. */
#define CLAWT_CALL_MEDIA_HEADER_BYTES (8)

/* The most one payload may be: a picture or a note; and anything else. */
#define CLAWT_CALL_MEDIA_MAX_PICTURE (2 * 1024 * 1024)
#define CLAWT_CALL_MEDIA_MAX_OTHER (64 * 1024)

/* The rate a caller's sound is sent at, in samples a second. */
#define CLAWT_CALL_MEDIA_CALLER_RATE (16000)

/**
 * ClawtCallMediaKind:
 * @CLAWT_CALL_MEDIA_READY: to the client, once, first: a JSON object with
 *   `format` and `caller_rate`
 * @CLAWT_CALL_MEDIA_SOUND: either way: a number, a sample rate and 16-bit
 *   little-endian mono samples
 * @CLAWT_CALL_MEDIA_PLAYED: to the helper: the number of the last sound
 *   that has come out of the speaker
 * @CLAWT_CALL_MEDIA_FLUSH: to the client: forget the sound not yet played
 * @CLAWT_CALL_MEDIA_PICTURE: where it is from and a JPEG;
 *   with no JPEG, that source is off
 * @CLAWT_CALL_MEDIA_BYE: either way: a JSON object with `reason`; the
 *   sender closes after it
 * @CLAWT_CALL_MEDIA_NOTE: between the daemon and its helper only: a JSON
 *   object with `kind`
 *
 * What one media frame is.  The numbers are the wire's.
 *
 * Since: 0.107.0
 */
typedef enum {
	CLAWT_CALL_MEDIA_READY = 1,
	CLAWT_CALL_MEDIA_SOUND = 2,
	CLAWT_CALL_MEDIA_PLAYED = 3,
	CLAWT_CALL_MEDIA_FLUSH = 4,
	CLAWT_CALL_MEDIA_PICTURE = 5,
	CLAWT_CALL_MEDIA_BYE = 6,
	CLAWT_CALL_MEDIA_NOTE = 7
} ClawtCallMediaKind;

/**
 * ClawtCallPicture:
 * @CLAWT_CALL_PICTURE_CAMERA: the caller's camera
 * @CLAWT_CALL_PICTURE_SCREEN: the caller's screen
 * @CLAWT_CALL_PICTURE_FACE: the agent's face, from the helper; for a
 *   caller's end that draws none itself (since 0.109.0)
 * @CLAWT_CALL_PICTURE_AGENT_SCREEN: the agent's screen, likewise (since
 *   0.109.0)
 *
 * Where a call's picture is from.
 *
 * Since: 0.107.0
 */
typedef enum {
	CLAWT_CALL_PICTURE_CAMERA = 1,
	CLAWT_CALL_PICTURE_SCREEN = 2,
	CLAWT_CALL_PICTURE_FACE = 3,
	CLAWT_CALL_PICTURE_AGENT_SCREEN = 4
} ClawtCallPicture;

/**
 * clawt_call_media_frame:
 * @kind: what it is
 * @payload: (nullable) (array length=length) (element-type guint8): what
 *   it carries
 * @length: the size of @payload
 *
 * Returns: (transfer full): one frame, ready to write
 *
 * Since: 0.107.0
 */
GBytes *clawt_call_media_frame(ClawtCallMediaKind  kind,
                               const void         *payload,
                               gsize               length);

/**
 * clawt_call_media_sound:
 * @number: which piece this is; each is one more than the last
 * @rate: samples a second
 * @pcm: 16-bit little-endian mono samples
 *
 * Returns: (transfer full): a %CLAWT_CALL_MEDIA_SOUND frame
 *
 * Since: 0.107.0
 */
GBytes *clawt_call_media_sound(guint32 number, guint32 rate, GBytes *pcm);

/**
 * clawt_call_media_played:
 * @number: the last piece that has been heard
 *
 * Returns: (transfer full): a %CLAWT_CALL_MEDIA_PLAYED frame
 *
 * Since: 0.107.0
 */
GBytes *clawt_call_media_played(guint32 number);

/**
 * clawt_call_media_picture:
 * @source: where it is from
 * @jpeg: (nullable): the picture, or %NULL when the source is off
 *
 * Returns: (transfer full): a %CLAWT_CALL_MEDIA_PICTURE frame
 *
 * Since: 0.107.0
 */
GBytes *clawt_call_media_picture(ClawtCallPicture source, GBytes *jpeg);

/**
 * clawt_call_media_json:
 * @kind: %CLAWT_CALL_MEDIA_READY, %CLAWT_CALL_MEDIA_BYE or
 *   %CLAWT_CALL_MEDIA_NOTE
 * @object: (transfer none): what it says
 *
 * Returns: (transfer full): a frame with a JSON object in it
 *
 * Since: 0.107.0
 */
GBytes *clawt_call_media_json(ClawtCallMediaKind kind, JsonObject *object);

/**
 * clawt_call_media_parse_json:
 * @payload: a payload that carries JSON
 *
 * Returns: (transfer full) (nullable): the object, or %NULL when it is not
 *   one
 *
 * Since: 0.107.0
 */
JsonObject *clawt_call_media_parse_json(GBytes *payload);

/**
 * clawt_call_media_parse_sound:
 * @payload: a %CLAWT_CALL_MEDIA_SOUND payload
 * @number: (out): which piece
 * @rate: (out): samples a second, 8000 to 48000
 * @pcm: (out) (transfer full): the samples, a whole number of them
 *
 * Returns: %FALSE when it is not one
 *
 * Since: 0.107.0
 */
gboolean clawt_call_media_parse_sound(GBytes   *payload,
                                      guint32  *number,
                                      guint32  *rate,
                                      GBytes  **pcm);

/**
 * clawt_call_media_parse_played:
 * @payload: a %CLAWT_CALL_MEDIA_PLAYED payload
 * @number: (out): the last piece heard
 *
 * Returns: %FALSE when it is not one
 *
 * Since: 0.107.0
 */
gboolean clawt_call_media_parse_played(GBytes *payload, guint32 *number);

/**
 * clawt_call_media_parse_picture:
 * @payload: a %CLAWT_CALL_MEDIA_PICTURE payload
 * @source: (out): where it is from
 * @jpeg: (out) (transfer full) (nullable): the picture, or %NULL when the
 *   source is off
 *
 * Returns: %FALSE when it is not one, or what it carries is no JPEG
 *
 * Since: 0.107.0
 */
gboolean clawt_call_media_parse_picture(GBytes            *payload,
                                        ClawtCallPicture  *source,
                                        GBytes           **jpeg);

/**
 * ClawtCallMediaReader: (skip)
 *
 * Takes bytes as they come and gives back whole frames.
 *
 * Since: 0.107.0
 */
typedef struct _ClawtCallMediaReader ClawtCallMediaReader;

/**
 * clawt_call_media_reader_new: (skip)
 *
 * Returns: (transfer full): a reader that has seen nothing
 *
 * Since: 0.107.0
 */
ClawtCallMediaReader *clawt_call_media_reader_new(void);

/**
 * clawt_call_media_reader_free: (skip)
 * @self: a reader
 *
 * Since: 0.107.0
 */
void clawt_call_media_reader_free(ClawtCallMediaReader *self);

/**
 * clawt_call_media_reader_push: (skip)
 * @self: a reader
 * @data: what arrived
 * @length: how much
 *
 * Since: 0.107.0
 */
void clawt_call_media_reader_push(ClawtCallMediaReader *self,
                                  const void           *data,
                                  gsize                 length);

/**
 * clawt_call_media_reader_next: (skip)
 * @self: a reader
 * @kind: (out): what the frame is
 * @payload: (out) (transfer full): what it carries
 * @error: return location for a #GError
 *
 * The next whole frame.  One with a kind this build does not know is
 * skipped, so a newer peer may send more.  A header that is not one, or a
 * payload over its limit, is an error the moment the header has been
 * read, before any of the payload is kept; the reader is then finished.
 *
 * Returns: %FALSE when there is none yet, or on @error
 *
 * Since: 0.107.0
 */
gboolean clawt_call_media_reader_next(ClawtCallMediaReader  *self,
                                      ClawtCallMediaKind    *kind,
                                      GBytes               **payload,
                                      GError               **error);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtCallMediaReader, clawt_call_media_reader_free)

G_END_DECLS
