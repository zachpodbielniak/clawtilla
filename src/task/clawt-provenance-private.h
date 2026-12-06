/*
 * clawt-provenance-private.h - Test doors into the provenance ledger
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Not installed and not in <clawtilla.h>: for tests in this tree only.
 */

#pragma once

#include "task/clawt-provenance.h"

G_BEGIN_DECLS

/*
 * clawt_provenance_set_write_delay:
 * @self: a ClawtProvenance
 * @milliseconds: how long the writer sleeps before writing each batch;
 *   0 for none
 *
 * A disk this slow, for the test that proves a slow ledger never holds
 * up the loop that records into it (R5).
 */
void clawt_provenance_set_write_delay(ClawtProvenance *self,
                                      guint            milliseconds);

/*
 * clawt_provenance_set_git_timeout:
 * @seconds: how long one git command may run; 0 for the default (30)
 *
 * Process-wide, for the test that proves a repository cannot hold a
 * worker for ever.
 */
void clawt_provenance_set_git_timeout(guint seconds);

/*
 * clawt_provenance_set_confine:
 * @confine: %FALSE to run every reading git command unconfined
 *
 * Process-wide, for the tests that prove a defence holds without the
 * Landlock confinement behind it (#149 round 2).  An agent's question is
 * then answered unconfined too, which nothing outside a test may do.
 */
void clawt_provenance_set_confine(gboolean confine);

/*
 * clawt_provenance_empty_tree_parent:
 * @error: (nullable): where a directory that cannot be made, or is not a
 *   private one of this user's, is said
 *
 * The directory a question's empty work tree is made in now, made 0700 if
 * it is not there (#149 round 4), for the test that it is not the
 * temporary directory.
 *
 * Returns: (transfer full) (nullable): its path
 */
gchar *clawt_provenance_empty_tree_parent(GError **error);

/* Says the door above exists, for a test built against older trees. */
#define CLAWT_PROVENANCE_HAS_CONFINE 1

G_END_DECLS
