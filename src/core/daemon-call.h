/*
 * daemon-call.h - Calls that are not on a client of ours
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private to the daemon.  daemon-call.c holds a call, whoever makes it;
 * daemon-call-matrix.c brings the ones an agent's libreclaw carries, and
 * daemon-call-ring.c the ones an agent makes to the operator.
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

/* A call the agent made, once it is answered. */
typedef struct {
	const gchar *id;         /* the ring's, and then the call's */
	const gchar *reason;
	const gchar *say;        /* its first words, or empty */
	const gchar *notes;      /* what it has to know, or empty */
} ClawtCallPlaced;

/* An envelope id that starts so is answered here and by no agent tool. */
#define CLAWT_CALL_SEED_PREFIX "call-seed-"

/* ── daemon-call.c, for daemon-call-matrix.c ─────────────────────── */

/* Whether calls are set up and @agent's settings let it be on one. */
gboolean clawt_daemon_calls_offered(ClawtDaemon *self, const gchar *agent);

/* Whether @agent can be called now: it may be, it can, and it is free. */
gboolean clawt_daemon_calls_may(ClawtDaemon *self, const gchar *agent,
                                GError **error);

/*
 * Opens a call with @guest; what carries it joins with its token.  The
 * speech services' keys have to have been asked for before.  @placed is
 * %NULL unless the agent made it.  The call is the daemon's.
 */
ClawtCall *clawt_daemon_calls_open(ClawtDaemon *self, const gchar *agent,
                                   const ClawtCallGuest *guest,
                                   const ClawtCallPlaced *placed,
                                   GError **error);

/*
 * `call.start` by @client, or their answer to a call @placed.  @opened is
 * whether there is a call now: the reply may also be a refusal, or %NULL
 * when a key is asked for first and @request comes again.
 */
JsonNode *clawt_daemon_calls_begin(ClawtDaemon *self, JsonNode *request,
                                   const gchar *agent, guint64 client,
                                   const ClawtCallPlaced *placed,
                                   gboolean *opened);

/* Whether the operator is on a call, here or where @user is them. */
gboolean clawt_daemon_calls_operator_busy(ClawtDaemon *self,
                                          const gchar *user);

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

/*
 * Has @agent ring @user in their direct chat, for the ring @id.  %FALSE,
 * saying why, when it cannot; what becomes of it goes to the ring.
 */
gboolean clawt_daemon_calls_matrix_place(ClawtDaemon *self,
                                         const gchar *agent,
                                         const gchar *id, const gchar *user,
                                         GError **error);

/* The ring @id is over; a call that came of it over Matrix is not. */
void clawt_daemon_calls_matrix_unplace(ClawtDaemon *self, const gchar *id,
                                       const gchar *reason);

/* ── daemon-call-ring.c ──────────────────────────────────────────── */

void clawt_daemon_rings_start(ClawtDaemon *self);
void clawt_daemon_rings_stop(ClawtDaemon *self);
/* Test only: how long a ring is, whatever calls.ring_seconds says. */
void clawt_daemon_rings_set_ms(ClawtDaemon *self, guint milliseconds);
void clawt_daemon_rings_agent_gone(ClawtDaemon *self, const gchar *agent);

/* The two of ClawtMcpCallHooks that are about calling the operator. */
gboolean clawt_daemon_rings_may(const gchar *agent, gpointer user_data);
void clawt_daemon_rings_ring(const gchar *agent, const gchar *reason,
                             const gchar *say, const gchar *notes,
                             ClawtMcpMediaReply reply, gpointer reply_data,
                             gpointer user_data);

/* What is ringing now (transfer full), for `call.status`. */
JsonArray *clawt_daemon_rings_to_json(ClawtDaemon *self);

/* `call.answer` and `call.decline`. */
JsonNode *clawt_daemon_rings_handle(ClawtDaemon *self, const gchar *kind,
                                    JsonNode *request, JsonObject *payload,
                                    guint64 client);

/*
 * What became of a ring over Matrix.  _hold(): they took it, so it does
 * not run out while it is connected; %FALSE when it is over.  _placed()
 * fills @placed with strings of the ring's.
 */
gboolean clawt_daemon_rings_hold(ClawtDaemon *self, const gchar *id);
gboolean clawt_daemon_rings_placed(ClawtDaemon *self, const gchar *id,
                                   ClawtCallPlaced *placed);
void clawt_daemon_rings_answered(ClawtDaemon *self, const gchar *id,
                                 const gchar *where);
void clawt_daemon_rings_declined(ClawtDaemon *self, const gchar *id);
void clawt_daemon_rings_failed(ClawtDaemon *self, const gchar *id,
                               const gchar *why);

G_END_DECLS
