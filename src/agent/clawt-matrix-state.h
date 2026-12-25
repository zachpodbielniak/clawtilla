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
 * @agent_state_dir: an agent's state directory, `<top>/agents/<id>`
 * @timeout_seconds: how long to let it run before killing it; 0 for
 *   %CLAWT_MATRIX_FORGET_TIMEOUT_SECONDS
 * @error: (nullable): return location for an error
 *
 * Runs `libreclaw matrix-forget -c CONFIG --yes` for each name the agent
 * has Matrix encryption state under, which deletes it the way libreclaw
 * wrote it: its root key overwritten with zeros first, nothing followed
 * through a symlink.  CONFIG is written for the call, in a directory of
 * its own under `<top>/launch`, and removed after it: the `config.yaml` in
 * the state directory can be the agent's to edit, and what it named was
 * deleted.  clawtillad cannot delete the state itself -- it is in the
 * libreclaw executable only, which a `make MATRIX_GLIB=1` build has
 * (decision 0b6f1393) -- so whoever deletes an agent runs this first,
 * with the agent stopped, and removes its directories after.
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

/**
 * clawt_matrix_state_tidy:
 * @state_root: the daemon's state directory
 *
 * Queues the removal of what clawt_matrix_state_forget() keeps its
 * configuration in while it runs, where a daemon that ended during one
 * left it.  Only before anything of this process runs one.  Never blocks
 * on the removal (clawt_store_writer_remove_tree()).
 *
 * Returns: how many directories there were
 *
 * Since: 0.106.0
 */
guint clawt_matrix_state_tidy(const gchar *state_root);

/**
 * clawt_libreclaw_has_matrix_glib:
 * @libreclaw: the libreclaw executable an agent would run
 * @out_has: (out): whether it has the matrix-glib channel, when this
 *   returns %TRUE
 * @error: (nullable): return location for an error
 *
 * Whether a libreclaw executable was built with the encrypted Matrix
 * channel (`MATRIX_GLIB=1`, the default since 0.94.0), read from the
 * file rather than by running it.
 *
 * A libreclaw built without the channel starts an agent whose Matrix
 * integration says `backend: matrix-glib` or `encryption: true`, refuses
 * the channel and runs on without its rooms -- an agent that looks
 * configured and hears nothing (VENTURE #717).  The answer comes from
 * the binary's text: only a build with the channel dispatches the
 * `matrix-forget` subcommand, which clawt_matrix_state_forget() already
 * depends on, so the word is in the file exactly when the channel is.
 * tests/test-matrix-state.c pins that against the libreclaw this tree
 * built, in whichever setting it was built.
 *
 * Two answers are kept apart, as they must be: %TRUE with @out_has set
 * is "it said", and %FALSE with @error set is "it did not say" -- a file
 * that is missing or unreadable.  A caller that refuses something on
 * this refuses only on the first.
 *
 * Remembered per path, and read again when the file's identity, size or
 * modification time changes, so a rebuild in place is noticed.  Reads
 * the file once per build of it, mapped: safe from any thread.
 *
 * Since: 0.94.0
 *
 * Returns: %TRUE when @out_has holds the answer
 */
gboolean clawt_libreclaw_has_matrix_glib(const gchar  *libreclaw,
                                         gboolean     *out_has,
                                         GError      **error);

G_END_DECLS
