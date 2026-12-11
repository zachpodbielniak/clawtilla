/*
 * clawt-sd-notify.h - Telling systemd that the daemon is up and alive
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The sd_notify(3) protocol without libsystemd: one datagram of text to
 * the AF_UNIX socket $NOTIFY_SOCKET names.  Not part of the public API.
 *
 * Nothing here blocks.  Every send is a single non-blocking sendto(), so
 * it may be made from the main loop -- which is the point of the watchdog
 * ping: it arrives only while the loop is dispatching.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* How much longer systemd is asked to wait for each agent being started. */
#define CLAWT_SD_NOTIFY_START_EXTENSION_USEC (300 * G_USEC_PER_SEC)

typedef struct _ClawtSdNotify ClawtSdNotify;

ClawtSdNotify *clawt_sd_notify_new(void);
void           clawt_sd_notify_ready(ClawtSdNotify *self,
                                     GMainContext *context);
void           clawt_sd_notify_extend_start(ClawtSdNotify *self);
void           clawt_sd_notify_stopping(ClawtSdNotify *self);
void           clawt_sd_notify_draining(ClawtSdNotify *self);
void           clawt_sd_notify_free(ClawtSdNotify *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtSdNotify, clawt_sd_notify_free)

G_END_DECLS
