/*
 * clawt-test-gst.h - What a test needs of GStreamer
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawtilla links GStreamer and finds its elements when it runs, so a
 * machine that built everything may still have no pngenc.  `make test`
 * says so once, before it starts (tools/clawt-test-deps-check.sh); a
 * binary run by hand skips what it cannot do, for the same reason.
 */

#pragma once

#include <gst/gst.h>

/*
 * Whether @element is installed.  When it is not the test is skipped with
 * @package, the Fedora package that has it, and the caller returns.
 */
static inline gboolean
clawt_test_has_element(const gchar *element, const gchar *package)
{
	GstElementFactory *factory;
	g_autofree gchar *reason = NULL;

	gst_init(NULL, NULL);
	factory = gst_element_factory_find(element);
	if (factory != NULL) {
		gst_object_unref(factory);
		return TRUE;
	}
	reason = g_strdup_printf("no GStreamer element \"%s\" (Fedora: %s)",
	                         element, package);
	g_test_skip(reason);
	return FALSE;
}

#define CLAWT_TEST_HAS_PNGENC() \
	clawt_test_has_element("pngenc", "gstreamer1-plugins-good")
#define CLAWT_TEST_HAS_JPEGENC() \
	clawt_test_has_element("jpegenc", "gstreamer1-plugins-good")
