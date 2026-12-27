/*
 * clawt-matrix-peer-call.h - The live Matrix peer's end of a call
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#include <matrix-glib.h>

typedef struct _PeerCall PeerCall;

/* Says one line of the peer's protocol. */
typedef void (*PeerCallSay)(const gchar *line);

/*
 * peer_call_new:
 * @client: a client that syncs
 * @room: the chat to call in
 * @machine: the client's encryption
 * @agent_id: who is called
 * @video: whether a camera goes with it
 * @ring: whether the agent is rung; not for a call that is being answered
 * @say: where its lines go
 *
 * Joins @room's call.  See the comment at the top of
 * clawt-matrix-peer-call.c for what it says.
 */
PeerCall *peer_call_new(MatrixClient        *client,
                        MatrixRoom          *room,
                        MatrixCryptoMachine *machine,
                        const gchar         *agent_id,
                        gboolean             video,
                        gboolean             ring,
                        PeerCallSay          say);

/* Says RUNG whenever the agent rings @room, for as long as this runs. */
void peer_call_watch(MatrixClient        *client,
                     MatrixRoom          *room,
                     MatrixCryptoMachine *machine,
                     const gchar         *agent_id,
                     PeerCallSay          say);

/* Says into the call what is in a WAV file. */
gboolean peer_call_speak(PeerCall *call, const gchar *path, GError **error);

/* Listens for the agent's tone again from now on. */
void peer_call_listen(PeerCall *call);

void peer_call_hang_up(PeerCall *call);

void peer_call_free(PeerCall *call);
