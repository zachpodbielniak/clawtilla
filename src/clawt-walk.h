/*
 * clawt-walk.h - A directory tree of any depth, in bounded descriptors
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private to the library: not in <clawtilla.h>.
 */

#pragma once

#include <glib.h>
#include <sys/stat.h>

G_BEGIN_DECLS

/*
 * The levels whose directory stays open, and the ones whose path is kept.
 * Everything below them costs one descriptor more, however deep it goes.
 */
#define CLAWT_WALK_KEPT_LEVELS (64)

typedef struct _ClawtWalk ClawtWalk;

typedef enum {
	CLAWT_WALK_FOUND,   /* an entry; the answer decides what is next */
	CLAWT_WALK_LEFT,    /* a directory that was entered is done */
	CLAWT_WALK_FAILED,  /* it could not be asked about or entered: @errnum */
	CLAWT_WALK_LOST     /* moved while it was walked; the rest of the levels
	                     * down to the one now in hand was not seen.  @name
	                     * and @info are NULL */
} ClawtWalkEvent;

typedef enum {
	CLAWT_WALK_NEXT,    /* do not enter it */
	CLAWT_WALK_ENTER,   /* a directory: what is in it next */
	CLAWT_WALK_STOP     /* no more of the walk */
} ClawtWalkAnswer;

/*
 * @dir is the directory @name is in, open.  Only the answer to FOUND says
 * whether to enter; to the others, anything but STOP goes on.
 */
typedef ClawtWalkAnswer (*ClawtWalkFunc)(
	ClawtWalk         *walk,
	ClawtWalkEvent     event,
	gint               dir,
	const gchar       *name,
	const struct stat *info,
	gint               errnum,
	gpointer           user_data
);

/*
 * Everything under @fd, which is taken over.  No link is followed, and
 * nothing is looked up from the top again.  %FALSE when it was stopped or
 * @fd could not be read (errno says why).
 */
gboolean clawt_walk(
	gint          fd,
	ClawtWalkFunc func,
	gpointer      user_data
);

/* How many directories below the top the one in hand is: 0 is the top. */
guint clawt_walk_get_depth(ClawtWalk *walk);

/*
 * The directory in hand, from the top, "" for the top itself; the first
 * CLAWT_WALK_KEPT_LEVELS names of it when it is deeper than that.
 */
const gchar *clawt_walk_get_where(ClawtWalk *walk);

G_END_DECLS
