/*
 * clawt-git-confine.h - Running git where a repository cannot reach out
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Not installed and not in <clawtilla.h>: the daemon's own plumbing for
 * the git it runs on repositories an agent can write (`why`, VENTURE
 * #149; the task checkout, VENTURE #176).  A Landlock ruleset and a
 * seccomp filter applied to the git process between fork and exec: it
 * reads only beneath the directories it is given (and /usr and a few
 * named /etc files), writes only beneath the ones it is given, executes
 * only git and git's ELF interpreter -- which itself runs any ELF it can
 * read, so the rules hold for whatever runs, not only for git -- creates
 * no socket of any kind, reaches no pathname UNIX socket where the kernel
 * can say so (Landlock ABI 9), and, where the kernel can, reaches no
 * abstract socket and signals no process outside itself.
 * docs/provenance.org says what that does and does not promise.
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * ClawtGitConfine:
 *
 * A Landlock ruleset for git, made once and handed to as many git
 * processes as need it.  Opaque.
 */
typedef struct _ClawtGitConfine ClawtGitConfine;

/*
 * clawt_git_confine_abi:
 *
 * The Landlock ABI this kernel offers.
 *
 * Returns: the ABI version, or 0 when Landlock is off or absent
 */
gint clawt_git_confine_abi(void);

/*
 * clawt_git_confine_new:
 * @read_beneath: (nullable) (array zero-terminated=1): the directories
 *   git may read beneath, besides /usr and the /etc files git needs;
 *   %NULL for everywhere
 * @write_beneath: (nullable) (array zero-terminated=1): the directories
 *   git may write beneath; %NULL for nowhere (/dev/null aside)
 * @error: (out) (optional): return location for a #GError
 *
 * Makes the ruleset.  A directory in either list that does not exist is
 * left out (git cannot reach what is not there).  Executing is allowed
 * for the git found on PATH and its ELF interpreter only: a filter, a
 * hook, an ssh or an editor a repository names cannot start -- unless it
 * is started through the interpreter, which can load any program it can
 * read, so this is a second line and never the only one.  What does run
 * creates no socket: socket() is refused and io_uring is absent.
 *
 * Returns: (transfer full) (nullable): the ruleset, or %NULL with
 *   %CLAWT_ERROR_NOT_SUPPORTED when this kernel has no Landlock or the
 *   build has no socket filter for its architecture, or another code when
 *   git or a directory could not be opened
 */
ClawtGitConfine *clawt_git_confine_new(const gchar * const *read_beneath,
                                       const gchar * const *write_beneath,
                                       GError             **error);

/*
 * clawt_git_confine_attach:
 * @self: a #ClawtGitConfine
 * @launcher: the launcher git will be spawned from
 * @error: (out) (optional): return location for a #GError
 *
 * Arranges for every process @launcher spawns to be confined by @self
 * before it executes anything.  A child that cannot be confined exits
 * with status 126 instead of running unconfined.  Sets @launcher's child
 * setup function, replacing any other.
 *
 * Returns: %TRUE, or %FALSE when the ruleset could not be duplicated
 */
gboolean clawt_git_confine_attach(ClawtGitConfine     *self,
                                  GSubprocessLauncher *launcher,
                                  GError             **error);

/*
 * clawt_git_confine_free:
 * @self: (nullable): a #ClawtGitConfine
 */
void clawt_git_confine_free(ClawtGitConfine *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtGitConfine, clawt_git_confine_free)

G_END_DECLS
