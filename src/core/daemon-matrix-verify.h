/*
 * daemon-matrix-verify.h - Matrix device verification as decision cards
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #476.  Private to the daemon: daemon-matrix-verify.c holds the
 * cards and the requests; clawt-daemon.c wires it to the link server and
 * daemon-misc.c lets the decision.* verbs reach it.  In a header of its
 * own rather than clawt-daemon-private.h, so the verbs that touch it are
 * the only files that see it.
 */

#pragma once

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

G_BEGIN_DECLS

/*
 * Every verification card's decision id starts with this.  A card lives
 * in memory, never in the decision store: the agent sends each open flow
 * again after every hello, and a flow outlives neither end.
 */
#define CLAWT_MATRIX_VERIFY_DECISION_PREFIX "mxv-"

/* What a card's `kind` member says on the wire. */
#define CLAWT_MATRIX_VERIFY_KIND "matrix_verification"

/* The open cards one agent may have at once (libreclaw allows 16 flows). */
#define CLAWT_MATRIX_VERIFY_MAX_CARDS (32)

/* How long an answer to a card may take to be acknowledged. */
#define CLAWT_MATRIX_VERIFY_DECIDE_SECONDS (30)

/* How long a start or a bootstrap may wait for the homeserver. */
#define CLAWT_MATRIX_VERIFY_REQUEST_SECONDS (180)

/*
 * How long a timed-out bootstrap is remembered: an answer arriving that
 * late still has its recovery key written.
 */
#define CLAWT_MATRIX_VERIFY_LATE_SECONDS (900)

void clawt_daemon_matrix_verify_setup(ClawtDaemon *self);
void clawt_daemon_matrix_verify_teardown(ClawtDaemon *self);

/*
 * The link server's two frames, relayed with the agent they came from.
 */
void clawt_daemon_on_matrix_verification(ClawtLinkServer *server,
                                         const gchar     *agent_id,
                                         JsonObject      *payload,
                                         gpointer         user_data);
void clawt_daemon_on_matrix_verify_result(ClawtLinkServer *server,
                                          const gchar     *agent_id,
                                          const gchar     *envelope_id,
                                          JsonObject      *payload,
                                          gpointer         user_data);

/*
 * The agent's link is gone (it stopped, or crashed): every card it had
 * closes, and every request waiting on it is answered as failed.
 */
void clawt_daemon_matrix_verify_link_lost(ClawtDaemon *self,
                                          const gchar *agent_id);

/* Whether @decision_id names a verification card (open or not). */
gboolean clawt_daemon_matrix_verify_owns(const gchar *decision_id);

/* Whose device the open card @decision_id is about, or %NULL. */
const gchar *clawt_daemon_matrix_verify_agent(ClawtDaemon *self,
                                              const gchar *decision_id);

/*
 * The open cards, oldest first, each as a decision object
 * (clawt_daemon_add_decision_object()) with `kind` and `verification`
 * added.  Returns how many were added.
 */
guint clawt_daemon_matrix_verify_list(ClawtDaemon *self,
                                      JsonBuilder *builder,
                                      gint64       now);

/* How many cards are open. */
guint clawt_daemon_matrix_verify_count_open(ClawtDaemon *self);

/*
 * decision.answer on a card: the operator's answer goes to that card's
 * agent as matrix.verify `decide`.  Returns the reply frame.
 */
JsonNode *clawt_daemon_matrix_verify_answer(ClawtDaemon *self,
                                            JsonNode    *request,
                                            const gchar *decision_id,
                                            const gchar *answer,
                                            const gchar *via);

/* decision.dismiss / decision.delete on a card: refused, in words. */
JsonNode *clawt_daemon_matrix_verify_refuse_close(ClawtDaemon *self,
                                                  JsonNode    *request,
                                                  const gchar *decision_id);

/* The matrix.verify.* client verbs (one family in the dispatch table). */
JsonNode *clawt_daemon_handle_matrix_verify(ClawtDaemon *self,
                                            const gchar *kind,
                                            JsonNode    *request,
                                            JsonObject  *payload,
                                            gboolean    *handled);

/*
 * For tests: the three waits, in milliseconds -- a card's answer, a
 * start or bootstrap, and how long a timed-out bootstrap is remembered.
 */
void clawt_daemon_matrix_verify_set_timings(ClawtDaemon *self,
                                            guint        decide_ms,
                                            guint        request_ms,
                                            guint        late_ms);

G_END_DECLS
