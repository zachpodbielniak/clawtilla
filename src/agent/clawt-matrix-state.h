/*
 * clawt-matrix-state.h - An agent's Matrix end-to-end encryption state
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/**
 * CLAWT_MATRIX_FORGET_TIMEOUT_SECONDS:
 *
 * How long clawt_matrix_state_forget() lets `libreclaw matrix-forget` run
 * before it kills it.  The removal is a few unlinks and one overwrite of
 * a 32-byte key; anything near this long is a libreclaw that hangs, and
 * the agent's files are removed without it.
 *
 * Since: 0.93.0
 */
#define CLAWT_MATRIX_FORGET_TIMEOUT_SECONDS (20)

/**
 * clawt_matrix_state_dir:
 * @agent_state_dir: an agent's state directory,
 *   `<daemon.state_dir>/agents/<id>` (clawt_config_agent_state_dir())
 * @agent_name: the agent's `agent.name` as rendered into its libreclaw
 *   config: its `name`, else its id
 *
 * Where libreclaw keeps the agent's Matrix end-to-end encryption state
 * (VENTURE #473/#475): `<session.persist_dir>/agents/<agent.name>/matrix`,
 * and clawtilla renders `session.persist_dir` as `<agent_state_dir>/sessions`.
 * libreclaw's `lc_matrix_glib_crypto_state_location()` is the other half;
 * tests/test-matrix-state.c renders a config and checks the two agree.
 *
 * It holds the agent's Matrix device: its identity keys, room keys and
 * the root key they are sealed under.  It is inside the agent's state
 * directory, so a bwrap-confined agent has it read-write through that
 * directory's bind, and deleting the agent removes it.
 *
 * Builds a path; no I/O.
 *
 * Since: 0.93.0
 *
 * Returns: (transfer full): the directory
 */
gchar *clawt_matrix_state_dir(const gchar *agent_state_dir,
                              const gchar *agent_name);

/**
 * clawt_matrix_state_present:
 * @agent_state_dir: an agent's state directory
 *
 * Whether any Matrix encryption state is there: a `matrix` directory
 * under `<agent_state_dir>/sessions/agents/<name>/` for any name, so a
 * renamed agent's old state counts too.
 *
 * Reads a directory: call it from a worker thread, never the daemon's
 * loop.
 *
 * Since: 0.93.0
 *
 * Returns: %TRUE when there is state to forget
 */
gboolean clawt_matrix_state_present(const gchar *agent_state_dir);

/**
 * clawt_matrix_state_forget:
 * @libreclaw: the libreclaw executable to run
 * @agent_state_dir: an agent's state directory, holding the `config.yaml`
 *   clawtilla rendered for it
 * @timeout_seconds: how long to let it run before killing it; 0 for
 *   %CLAWT_MATRIX_FORGET_TIMEOUT_SECONDS
 * @error: (nullable): return location for an error
 *
 * Runs `libreclaw matrix-forget -c <agent_state_dir>/config.yaml --yes`,
 * which deletes the agent's Matrix encryption state the way libreclaw
 * wrote it: its root key overwritten with zeros first, nothing followed
 * through a symlink.  clawtillad cannot do that itself -- the crypto
 * state is in the libreclaw executable only, which a `make MATRIX_GLIB=1`
 * build has (decision 0b6f1393) -- so whoever deletes an agent runs this
 * first, with the agent stopped, and removes its directories after.
 *
 * A libreclaw built without `MATRIX_GLIB=1` has no such subcommand and
 * fails (its own option parser refuses `--yes`); that is an error here,
 * and the caller's tree removal still deletes the files, without the
 * key overwrite.
 *
 * Spawns a process and waits for it, on a main context of its own: call
 * it from a worker thread.  On a thread that owns the default main
 * context it refuses, with %CLAWT_ERROR_FAILED, rather than block the
 * daemon's loop.
 *
 * Since: 0.93.0
 *
 * Returns: %TRUE when libreclaw ran and said it deleted it
 */
gboolean clawt_matrix_state_forget(const gchar  *libreclaw,
                                   const gchar  *agent_state_dir,
                                   guint         timeout_seconds,
                                   GError      **error);

G_END_DECLS
