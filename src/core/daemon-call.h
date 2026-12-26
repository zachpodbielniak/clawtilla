/*
 * daemon-call.h - Calls that are not on a client of ours
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private to the daemon.  daemon-call.c holds a call, whoever makes it;
 * daemon-call-matrix.c brings the ones an agent's libreclaw carries.
 */

#pragma once

#include "call/clawt-call.h"
#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

G_BEGIN_DECLS

/* Who is on a call, when it is not the operator at one of our clients. */
typedef struct {
	const gchar *sender;     /* whose words theirs are: matrix:@ada:... */
	const gchar *name;       /* their own word for themselves */
	const gchar *over;       /* what the call is held over: "Matrix" */
	gboolean     group;      /* others are on it, or may come */
	gboolean     trusted;    /* they are who they say */
	gboolean     video;      /* they are shown the agent's face */
} ClawtCallGuest;

/* An envelope id that starts so is answered here and by no agent tool. */
#define CLAWT_CALL_SEED_PREFIX "call-seed-"

/* ── daemon-call.c, for daemon-call-matrix.c ─────────────────────── */

/* Whether @agent can be called now: it may be, it can, and it is free. */
gboolean clawt_daemon_calls_may(ClawtDaemon *self, const gchar *agent,
                                GError **error);

/*
 * Opens a call with @guest; what carries it joins with its token.  The
 * speech services' keys have to have been asked for before.  The call is
 * the daemon's.
 */
ClawtCall *clawt_daemon_calls_open(ClawtDaemon *self, const gchar *agent,
                                   const ClawtCallGuest *guest,
                                   GError **error);

/* The call @id, or %NULL when it is over and written down. */
ClawtCall *clawt_daemon_calls_find(ClawtDaemon *self, const gchar *id);

/*
 * What was said where the call was made from: `NAME: words`, oldest first,
 * as written.  Nothing happens once the agent has been spoken to.
 */
void clawt_daemon_calls_seed(ClawtDaemon *self, const gchar *id,
                             GPtrArray *lines);

/* Joins a connection to the call its `call.media` names. */
gboolean clawt_daemon_calls_take_media(ClawtDaemon *self,
                                       JsonObject *payload,
                                       GIOStream *stream,
                                       GSocketConnection *connection,
                                       const gchar *answer, GError **error);

/* ── daemon-call-matrix.c ────────────────────────────────────────── */

/* `call.check` with `matrix`: what is missing for calls over Matrix. */
JsonNode *clawt_daemon_calls_matrix_check(ClawtDaemon *self,
                                          JsonNode *request,
                                          JsonObject *payload);

void clawt_daemon_calls_matrix_start(ClawtDaemon *self);
void clawt_daemon_calls_matrix_stop(ClawtDaemon *self);

/* The agent's link went: it has left every call by itself. */
void clawt_daemon_calls_matrix_agent_gone(ClawtDaemon *self,
                                          const gchar *agent);

/* A guest's call ended, and then: it was @written down, or was not. */
void clawt_daemon_calls_matrix_ended(ClawtDaemon *self, const gchar *id,
                                     const gchar *reason);
void clawt_daemon_calls_matrix_closed(ClawtDaemon *self, const gchar *id,
                                      const gchar *length,
                                      const gchar *written);

G_END_DECLS
