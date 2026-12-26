/*
 * clawt-call-portrait.c - The agent's own picture on a call
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * GTK draws an agent on a call itself.  A Matrix client is shown a camera,
 * and the camera is this: the same face from the same numbers
 * (clawt-face.c), painted into a plain buffer, so that the program that
 * carries a call needs no toolkit.
 */

#include "clawtilla.h"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <math.h>
#include <string.h>

#include "call/clawt-call-portrait.h"

#define WIDTH  CLAWT_CALL_PORTRAIT_WIDTH
#define HEIGHT CLAWT_CALL_PORTRAIT_HEIGHT

/* The face's box, in pixels: room around it, whatever a client cuts off. */
#define SIDE (280)

/* The ring round a picture: this far out, and this much more at a shout. */
#define RING_GAP   (6.0)
#define RING_WIDTH (3.0)
#define RING_MORE  (11.0)

/* How long one picture may take to encode or to decode. */
#define CONVERT_NS (5 * GST_SECOND)

struct _ClawtCallPortrait {
	gint     shape;
	guint32  seed;
	guint8   fill[3];
	guint8   eye[3];
	guint8   back[3];
	guint8   body[SIDE * SIDE];   /* how much of each pixel it covers */

	/* the agent's own picture, read at the first draw */
	gchar   *avatar;
	gchar   *workspace;
	gboolean follow;
	gint64   max_bytes;
	gboolean looked;
	GBytes  *picture;             /* SIDE x SIDE, RGB */

	GstElement *encoder;
	GstElement *in;
	GstElement *out;
};

static void
parse_color(const gchar *text, guint8 *rgb)
{
	guint i;

	/* `#rgb` or `#rrggbb`: clawt_avatar_color() lets nothing else by. */
	for (i = 0; i < 3; i++)
		rgb[i] = (guint8)(strlen(text) == 4
			? g_ascii_xdigit_value(text[1 + i]) * 17
			: g_ascii_xdigit_value(text[1 + i * 2]) * 16 +
			  g_ascii_xdigit_value(text[2 + i * 2]));
}

ClawtCallPortrait *
clawt_call_portrait_new(JsonObject *face)
{
	ClawtCallPortrait *self;
	const gchar *id;
	guint i;

	g_return_val_if_fail(face != NULL, NULL);

	self = g_new0(ClawtCallPortrait, 1);
	id = json_object_get_string_member_with_default(face, "id", "");
	self->seed = clawt_face_seed(id);
	self->shape = clawt_face_resolve(id,
		json_object_get_string_member_with_default(face, "face", NULL));
	/* There are no letters here to make initials of. */
	if (self->shape == CLAWT_FACE_INITIALS)
		self->shape = clawt_face_resolve(id, NULL);
	{
		const gchar *color = clawt_avatar_color(id,
			json_object_get_string_member_with_default(face, "name", NULL),
			json_object_get_string_member_with_default(face, "color", NULL));

		parse_color(color, self->fill);
		parse_color(clawt_face_eye_color(color), self->eye);
	}
	/* Its own colour, nearly dark: a face stands out from it whatever it is. */
	for (i = 0; i < 3; i++)
		self->back[i] = (guint8)(18 + self->fill[i] / 12);
	clawt_face_coverage(self->shape, SIDE, self->body);

	self->avatar = g_strdup(json_object_get_string_member_with_default(face,
		"avatar", NULL));
	self->workspace = g_strdup(json_object_get_string_member_with_default(
		face, "workspace", NULL));
	self->follow = json_object_get_boolean_member_with_default(face,
		"follow", FALSE);
	self->max_bytes = json_object_get_int_member_with_default(face,
		"max_bytes", 0);
	self->looked = self->workspace == NULL;
	return self;
}

void
clawt_call_portrait_free(ClawtCallPortrait *self)
{
	if (self == NULL)
		return;
	if (self->encoder != NULL)
		gst_element_set_state(self->encoder, GST_STATE_NULL);
	g_clear_pointer(&self->in, gst_object_unref);
	g_clear_pointer(&self->out, gst_object_unref);
	g_clear_pointer(&self->encoder, gst_object_unref);
	g_clear_pointer(&self->picture, g_bytes_unref);
	g_free(self->avatar);
	g_free(self->workspace);
	g_free(self);
}

/* ── Painting ────────────────────────────────────────────────────── */

static void
blend(guint8 *pixel, const guint8 *color, gdouble much)
{
	guint i;

	if (much <= 0.0)
		return;
	much = MIN(much, 1.0);
	for (i = 0; i < 3; i++)
		pixel[i] = (guint8)(pixel[i] + (color[i] - pixel[i]) * much + 0.5);
}

/* An eye or a mouth: a rounded rectangle in the face's unit box. */
static void
paint_eye(guint8 *rgb, const ClawtFaceEye *eye, const guint8 *color)
{
	gdouble half = SIDE / 2.0;
	gdouble cx = WIDTH / 2.0 + eye->x * half;
	gdouble cy = HEIGHT / 2.0 + eye->y * half;
	gdouble w = eye->width * half / 2.0;
	gdouble h = eye->height * half / 2.0;
	gdouble r = MIN(eye->radius * half, MIN(w, h));
	gint left = MAX(0, (gint)(cx - w) - 1);
	gint right = MIN(WIDTH - 1, (gint)(cx + w) + 1);
	gint top = MAX(0, (gint)(cy - h) - 1);
	gint bottom = MIN(HEIGHT - 1, (gint)(cy + h) + 1);
	gint x, y;

	for (y = top; y <= bottom; y++)
		for (x = left; x <= right; x++) {
			/* How far the pixel's middle is outside the edge. */
			gdouble dx = MAX(fabs(x + 0.5 - cx) - (w - r), 0.0);
			gdouble dy = MAX(fabs(y + 0.5 - cy) - (h - r), 0.0);
			gdouble out = sqrt(dx * dx + dy * dy) - r;

			blend(rgb + (y * WIDTH + x) * 3, color, 0.5 - out);
		}
}

/* The picture as a disc, in a ring that is wider the louder it speaks. */
static void
paint_picture(ClawtCallPortrait *self, gdouble mouth, guint8 *rgb)
{
	const guint8 *picture = g_bytes_get_data(self->picture, NULL);
	gdouble disc = SIDE / 2.0;
	gdouble inner = disc + RING_GAP;
	gdouble outer = inner + RING_WIDTH + RING_MORE * mouth;
	gint x, y;

	for (y = 0; y < HEIGHT; y++)
		for (x = 0; x < WIDTH; x++) {
			gdouble dx = x + 0.5 - WIDTH / 2.0;
			gdouble dy = y + 0.5 - HEIGHT / 2.0;
			gdouble r = sqrt(dx * dx + dy * dy);
			guint8 *pixel = rgb + (y * WIDTH + x) * 3;

			if (r < disc + 1.0) {
				gint px = CLAMP(x - (WIDTH - SIDE) / 2, 0, SIDE - 1);
				gint py = CLAMP(y - (HEIGHT - SIDE) / 2, 0, SIDE - 1);

				blend(pixel, picture + (py * SIDE + px) * 3,
				      disc - r + 0.5);
			} else if (mouth > 0.0) {
				blend(pixel, self->fill,
				      MIN(r - inner + 0.5, outer - r + 0.5));
			}
		}
}

void
clawt_call_portrait_paint(ClawtCallPortrait *self, gint64 now_ms,
                          gdouble mouth, guint8 *rgb)
{
	ClawtFacePose pose = { 0.0, 0.0, 0.0 };
	ClawtFaceEyes eyes;
	ClawtFaceEye lips;
	guint i;
	gint x, y;

	g_return_if_fail(self != NULL && rgb != NULL);

	mouth = CLAMP(mouth, 0.0, 1.0);
	for (i = 0; i < WIDTH * HEIGHT; i++)
		memcpy(rgb + i * 3, self->back, 3);
	if (self->picture != NULL) {
		paint_picture(self, mouth, rgb);
		return;
	}

	for (y = 0; y < SIDE; y++)
		for (x = 0; x < SIDE; x++)
			blend(rgb + ((y + (HEIGHT - SIDE) / 2) * WIDTH + x +
			             (WIDTH - SIDE) / 2) * 3,
			      self->fill, self->body[y * SIDE + x] / 255.0);
	pose.blink = clawt_face_blink_at(self->seed, now_ms);
	clawt_face_eyes(self->shape, &pose, &eyes);
	clawt_face_mouth(self->shape, &pose, mouth, &lips);
	paint_eye(rgb, &eyes.left, self->eye);
	paint_eye(rgb, &eyes.right, self->eye);
	paint_eye(rgb, &lips, self->eye);
}

/* ── Encoding ────────────────────────────────────────────────────── */

static GstElement *
pipeline_new(const gchar *description, GstElement **in, GstElement **out,
             GError **error)
{
	GstElement *pipeline;

	if (!gst_init_check(NULL, NULL, error))
		return NULL;
	pipeline = gst_parse_launch_full(description, NULL,
	                                 GST_PARSE_FLAG_FATAL_ERRORS, error);
	if (pipeline == NULL)
		return NULL;
	gst_object_ref_sink(pipeline);
	*in = gst_bin_get_by_name(GST_BIN(pipeline), "in");
	*out = gst_bin_get_by_name(GST_BIN(pipeline), "out");
	gst_element_set_state(pipeline, GST_STATE_PLAYING);
	return pipeline;
}

/* One buffer in, one out.  Waits for it. */
static GBytes *
convert(GstElement *pipeline, GstElement *in, GstElement *out, GBytes *bytes,
        GError **error)
{
	g_autoptr(GstSample) sample = NULL;
	g_autoptr(GstMessage) message = NULL;
	g_autoptr(GstBus) bus = NULL;
	g_autoptr(GError) why = NULL;
	GstBuffer *buffer;
	GstMapInfo map;
	GBytes *result = NULL;

	gst_app_src_push_buffer(GST_APP_SRC(in), gst_buffer_new_wrapped_bytes(
		bytes));
	sample = gst_app_sink_try_pull_sample(GST_APP_SINK(out), CONVERT_NS);
	buffer = sample != NULL ? gst_sample_get_buffer(sample) : NULL;
	if (buffer != NULL && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
		result = g_bytes_new(map.data, map.size);
		gst_buffer_unmap(buffer, &map);
		return result;
	}
	bus = gst_element_get_bus(pipeline);
	message = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
	if (message != NULL)
		gst_message_parse_error(message, &why, NULL);
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
	            "a picture could not be converted: %s",
	            why != NULL ? why->message : "it took too long");
	return NULL;
}

/* A picture somebody made, as @shape says.  Waits for it. */
static GBytes *
convert_image(GBytes *image, const gchar *shape, GError **error)
{
	g_autofree gchar *description = g_strdup_printf(
		/* In software: a picture is not worth waking the graphics card. */
		"appsrc name=in ! decodebin force-sw-decoders=true "
		"! videoconvert ! videoscale ! %s "
		"! appsink name=out sync=false", shape);
	GstElement *in = NULL;
	GstElement *out = NULL;
	GstElement *pipeline = pipeline_new(description, &in, &out, error);
	GBytes *result;

	if (pipeline == NULL)
		return NULL;
	result = convert(pipeline, in, out, image, error);
	gst_element_set_state(pipeline, GST_STATE_NULL);
	gst_object_unref(in);
	gst_object_unref(out);
	gst_object_unref(pipeline);
	return result;
}

GBytes *
clawt_call_picture_shrink(GBytes *image, guint side, GError **error)
{
	g_autofree gchar *shape = NULL;

	g_return_val_if_fail(image != NULL && side > 0, NULL);

	shape = g_strdup_printf("video/x-raw,width=[1,%u],height=[1,%u],"
		"pixel-aspect-ratio=1/1 ! videoconvert ! jpegenc quality=80", side,
		side);
	return convert_image(image, shape, error);
}

/* The agent's own picture, if it has one that can be read. */
static void
read_picture(ClawtCallPortrait *self)
{
	g_autoptr(GBytes) image = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = clawt_avatar_resolve_path(self->avatar,
	                                                   self->workspace);
	g_autofree gchar *mime = NULL;
	g_autofree gchar *etag = NULL;
	g_autofree gchar *shape = NULL;
	guchar *data = NULL;
	gsize length = 0;

	self->looked = TRUE;
	if (path == NULL)
		return;
	if (clawt_avatar_read(self->avatar, self->workspace, self->follow,
	                      self->max_bytes, &data, &length, &mime, &etag,
	                      &error)) {
		image = g_bytes_new_take(data, length);
		/* The middle of it, as every client shows it. */
		shape = g_strdup_printf("aspectratiocrop aspect-ratio=1/1 "
			"! videoscale ! video/x-raw,format=RGB,width=%d,height=%d",
			SIDE, SIDE);
		self->picture = convert_image(image, shape, &error);
	}
	if (self->picture != NULL &&
	    g_bytes_get_size(self->picture) < SIDE * SIDE * 3)
		g_clear_pointer(&self->picture, g_bytes_unref);
	/* It has a face either way. */
	if (self->picture == NULL)
		g_message("call: the agent's picture is not shown: %s",
		          error != NULL ? error->message : "it is cut short");
}

GBytes *
clawt_call_portrait_draw(ClawtCallPortrait *self, gint64 now_ms,
                         gdouble mouth, GError **error)
{
	g_autoptr(GBytes) painted = NULL;
	guint8 *rgb;

	g_return_val_if_fail(self != NULL, NULL);

	if (!self->looked)
		read_picture(self);
	if (self->encoder == NULL) {
		g_autofree gchar *description = g_strdup_printf(
			"appsrc name=in caps=video/x-raw,format=RGB,width=%d,height=%d,"
			"framerate=0/1 ! videoconvert ! jpegenc quality=85 "
			"! appsink name=out sync=false", WIDTH, HEIGHT);

		self->encoder = pipeline_new(description, &self->in, &self->out,
		                             error);
		if (self->encoder == NULL)
			return NULL;
	}
	rgb = g_malloc(WIDTH * HEIGHT * 3);
	clawt_call_portrait_paint(self, now_ms, mouth, rgb);
	painted = g_bytes_new_take(rgb, WIDTH * HEIGHT * 3);
	return convert(self->encoder, self->in, self->out, painted, error);
}
