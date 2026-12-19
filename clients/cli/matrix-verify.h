/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * matrix-verify.h - `clawtilla matrix`: Matrix device verification
 *
 * Copyright (C) 2026
 *
 * This file is part of clawtilla.  VENTURE #476.
 */
#pragma once

#include <clawtilla.h>

#include <stdio.h>

G_BEGIN_DECLS

/**
 * ClawtCliConnectFunc:
 *
 * Connects to the daemon the way every other verb does (main.c's
 * connect_to_daemon(): --host, --profile, then the local socket).
 *
 * Returns: (transfer full) (nullable): the client, or %NULL having said
 *   why
 */
typedef ClawtClient *(*ClawtCliConnectFunc)(void);

/**
 * ClawtCliSecretFunc:
 * @prompt: what to ask on a terminal
 *
 * Reads one secret line: from a terminal with echo off, or from stdin.
 *
 * Returns: (transfer full) (nullable): the line, allocated with malloc()
 *   -- free() it, after wiping it
 */
typedef gchar *(*ClawtCliSecretFunc)(const gchar *prompt);

/**
 * clawt_cli_matrix_follow:
 * @client: a connected client; subscribed to the event stream here
 * @agent: the agent whose device is being verified
 * @flow_id: (nullable): the flow `matrix.verify.start` returned, or
 *   %NULL for the agent's first card
 * @in_fd: where answers are read from (stdin's descriptor), watched on
 *   the client's context so a cancel is seen while nobody types
 * @out: where the prompt is written (stdout)
 * @timeout_seconds: how long to follow it at most
 *
 * `verify --wait`: follows one verification card over the event stream
 * with a #ClawtVerifyPrompts, prints the emoji and the numbers when they
 * arrive, asks "Do they match? [y/n/c]" (or Accept for an incoming
 * request), answers the card, and prints how it ended.
 *
 * Returns: %EXIT_SUCCESS only when the device was verified; a mismatch,
 *   a cancel, a timeout or the end of @in is %EXIT_FAILURE
 */
int clawt_cli_matrix_follow(ClawtClient *client,
                            const gchar *agent,
                            const gchar *flow_id,
                            gint         in_fd,
                            FILE        *out,
                            guint        timeout_seconds);

/**
 * clawt_cli_matrix:
 * @argc: the CLI's argc
 * @argv: the CLI's argv; argv[1] is "matrix"
 * @connect: how to reach the daemon
 * @read_secret: how to read the account password
 *
 * `clawtilla matrix verify|bootstrap|status`.
 *
 * Returns: the exit status
 */
int clawt_cli_matrix(int                  argc,
                     char                *argv[],
                     ClawtCliConnectFunc  connect,
                     ClawtCliSecretFunc   read_secret);

G_END_DECLS
